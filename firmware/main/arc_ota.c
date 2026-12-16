#include "arc_ota.h"
#include "arc.h"
#include "arc_ble.h"
#include "arc_gfx.h"
#include "arc_state.h"
#include "arc_util.h"

#include <arpa/inet.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include "cJSON.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_pm.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_wireguard.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "freertos/task.h"
#include "lwip/stats.h"
#include "mbedtls/sha256.h"

#define OTA_STACK_BYTES 6144U
#define OTA_CHUNK_BYTES 4096U
#define OTA_REBOOT_DELAY_US 650000LL
#define OTA_RECV_TIMEOUT_S 15U
#define LOG_RING_BYTES 16384U
#define LOG_LINE_BUF_BYTES 192U

static const char *TAG = "arc_ota";

/* Permanent tasks whose remaining stack /health reports. Transient arc_ws reports its own (via
 * arc_voice_ws_stack_hwm()) because xTaskGetHandle() would race its deletion. */
static const char *const HEALTH_STACK_TASKS[] = {
    "arc_telemetry", "arc_network", "arc_voice", "arc_overtake", "lvgl", "tiT",
};

static httpd_handle_t s_server;
static uint32_t s_allowed_ip_be;
static char s_token[ARC_TOKEN_LEN];
static atomic_bool s_busy;
static esp_timer_handle_t s_reboot_timer;

static portMUX_TYPE s_log_mux = portMUX_INITIALIZER_UNLOCKED;
static char *s_log_ring;
static size_t s_log_head;
static size_t s_log_used;
static vprintf_like_t s_prev_vprintf;

/* Last failed heap allocation, for /health (size and caps may come from different failures). */
static atomic_uint_fast32_t s_alloc_fail_cnt;
static atomic_uint_fast32_t s_alloc_fail_size;
static atomic_uint_fast32_t s_alloc_fail_caps;

/* Runs inside the failing allocator, possibly with the cache off: atomic stores only, no allocation or logging. */
static void IRAM_ATTR record_failed_alloc(size_t size, uint32_t caps, const char *function_name)
{
    (void)function_name;
    atomic_store_explicit(&s_alloc_fail_size, (uint_fast32_t)size, memory_order_relaxed);
    atomic_store_explicit(&s_alloc_fail_caps, caps, memory_order_relaxed);
    atomic_fetch_add_explicit(&s_alloc_fail_cnt, 1U, memory_order_relaxed);
}

static int log_ring_vprintf(const char *fmt, va_list ap)
{
    int ret = 0;
    if (s_prev_vprintf) {
        va_list copy;
        va_copy(copy, ap);
        ret = s_prev_vprintf(fmt, copy);
        va_end(copy);
    }
    if (!s_log_ring || xPortInIsrContext()) {
        return ret;
    }
    char line[LOG_LINE_BUF_BYTES];
    int n = vsnprintf(line, sizeof(line), fmt, ap);
    if (n <= 0) {
        return ret;
    }
    size_t len = (size_t)n;
    if (len >= sizeof(line)) {
        len = sizeof(line) - 1U;
        line[len - 1U] = '\n';
    }
    taskENTER_CRITICAL(&s_log_mux);
    size_t first = LOG_RING_BYTES - s_log_head;
    if (first > len) {
        first = len;
    }
    memcpy(s_log_ring + s_log_head, line, first);
    if (len > first) {
        memcpy(s_log_ring, line + first, len - first);
    }
    s_log_head = (s_log_head + len) % LOG_RING_BYTES;
    s_log_used = (s_log_used + len >= LOG_RING_BYTES) ? LOG_RING_BYTES : (s_log_used + len);
    taskEXIT_CRITICAL(&s_log_mux);
    return s_prev_vprintf ? ret : n;
}

void arc_ota_log_init(void)
{
    if (s_log_ring) {
        return;
    }
    (void)heap_caps_register_failed_alloc_callback(record_failed_alloc);
    s_log_ring = (char *)heap_caps_malloc(LOG_RING_BYTES, ARC_PSRAM_CAPS);
    if (!s_log_ring) {
        return;
    }
    s_log_head = 0;
    s_log_used = 0;
    s_prev_vprintf = esp_log_set_vprintf(log_ring_vprintf);
}

static bool peer_is_allowed(httpd_req_t *req)
{
    if (s_allowed_ip_be == 0) {
        return false;
    }
    int fd = httpd_req_to_sockfd(req);
    if (fd < 0) {
        return false;
    }
    struct sockaddr_storage addr;
    socklen_t addr_len = sizeof(addr);
    if (getpeername(fd, (struct sockaddr *)&addr, &addr_len) != 0) {
        return false;
    }
    if (addr.ss_family == AF_INET) {
        const struct sockaddr_in *in4 = (const struct sockaddr_in *)&addr;
        return in4->sin_addr.s_addr == s_allowed_ip_be;
    }
#if defined(AF_INET6)
    if (addr.ss_family == AF_INET6) {
        const struct sockaddr_in6 *in6 = (const struct sockaddr_in6 *)&addr;
        static const uint8_t v4mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
        if (memcmp(in6->sin6_addr.s6_addr, v4mapped, sizeof(v4mapped)) == 0) {
            uint32_t v4 = 0;
            memcpy(&v4, in6->sin6_addr.s6_addr + 12, sizeof(v4));
            return v4 == s_allowed_ip_be;
        }
    }
#endif
    return false;
}

static bool request_is_authorized(httpd_req_t *req)
{
    if (!peer_is_allowed(req)) {
        return false;
    }
    char hdr[ARC_TOKEN_LEN + 8] = {0};
    if (httpd_req_get_hdr_value_str(req, "X-Arc-Token", hdr, sizeof(hdr)) != ESP_OK) {
        return false;
    }
    if (strlen(hdr) != ARC_TOKEN_LEN - 1U) {
        return false;
    }
    return arc_ct_equals(hdr, s_token, ARC_TOKEN_LEN - 1U);
}

static void reboot_timer_cb(void *arg)
{
    (void)arg;
    esp_restart();
}

static void schedule_reboot(void)
{
    if (!s_reboot_timer) {
        esp_timer_create_args_t args = {
            .callback = reboot_timer_cb,
            .arg = NULL,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "ota_reboot",
        };
        if (esp_timer_create(&args, &s_reboot_timer) != ESP_OK) {
            esp_restart();
            return;
        }
    }
    (void)esp_timer_stop(s_reboot_timer);
    if (esp_timer_start_once(s_reboot_timer, OTA_REBOOT_DELAY_US) != ESP_OK) {
        esp_restart();
    }
}

static esp_err_t send_json(httpd_req_t *req, const char *status, const char *body)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, body);
}

/* Remaining stack bytes never touched since the task started (NULL = calling task). */
static void add_stack_hwm(cJSON *obj, const char *name, TaskHandle_t task)
{
    cJSON_AddNumberToObject(obj, name, (double)(uxTaskGetStackHighWaterMark(task) * sizeof(StackType_t)));
}

static esp_err_t health_handler(httpd_req_t *req)
{
    if (!request_is_authorized(req)) {
        return send_json(req, "403 Forbidden", "{\"error\":\"forbidden\"}");
    }
    arc_telemetry_t snap;
    arc_state_snapshot(&snap);
    const esp_partition_t *running = esp_ota_get_running_partition();
    const char *part = (running && running->label[0]) ? running->label : "unknown";
    const char *time_src = (snap.time_source == ARC_TIME_NTP)
                               ? "NTP"
                               : ((snap.time_source == ARC_TIME_RTC) ? "RTC" : "NONE");
    uint16_t ble_itvl_ms = 0, ble_lat = 0, ble_sup_ms = 0;
    arc_ble_get_link_info(&ble_itvl_ms, &ble_lat, &ble_sup_ms);
    uint32_t wg_tx_ok = 0, wg_tx_err_mem = 0, wg_tx_err_out = 0;
    int wg_tx_last_err = 0;
    esp_wireguard_get_tx_stats(&wg_tx_ok, &wg_tx_err_mem, &wg_tx_err_out, &wg_tx_last_err);
    uint32_t min_free_int_kb =
        (uint32_t)(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024U);
    const uint32_t dma_caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA;
    size_t free_dma_b = heap_caps_get_free_size(dma_caps);
    size_t min_dma_b = heap_caps_get_minimum_free_size(dma_caps);
    size_t largest_dma_b = heap_caps_get_largest_free_block(dma_caps);
    uint32_t alloc_fail_cnt = (uint32_t)atomic_load(&s_alloc_fail_cnt);
    arc_usb_status_t usb;
    arc_usb_get_status(&usb);

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return send_json(req, "500 Internal Server Error", "{\"error\":\"oom\"}");
    }
    cJSON_AddStringToObject(root, "version", ARC_FW_VERSION);
    cJSON_AddStringToObject(root, "partition", part);
    cJSON_AddNumberToObject(root, "uptime_s", (double)snap.uptime_s);
    cJSON_AddStringToObject(root, "time", time_src);
    cJSON_AddNumberToObject(root, "rssi", (double)snap.wifi_rssi);
    cJSON_AddNumberToObject(root, "wifi_reconn", (double)snap.wifi_reconnects);
    cJSON_AddNumberToObject(root, "ble", (double)snap.ble_state);
    cJSON_AddNumberToObject(root, "ble_itvl_ms", (double)ble_itvl_ms);
    cJSON_AddNumberToObject(root, "ble_lat", (double)ble_lat);
    cJSON_AddNumberToObject(root, "ble_sup_ms", (double)ble_sup_ms);
    cJSON_AddNumberToObject(root, "voice_state", (double)snap.voice_state);
    cJSON_AddStringToObject(root, "voice_turn", arc_voice_turn_name(snap.voice_turn));
    cJSON_AddNumberToObject(root, "voice_tx", (double)snap.voice_tx_frames);
    cJSON_AddNumberToObject(root, "voice_rx", (double)snap.voice_rx_frames);
    cJSON_AddStringToObject(root, "voice_detail", snap.voice_detail);
    cJSON_AddNumberToObject(root, "overtake_state", (double)snap.overtake_state);
    cJSON_AddStringToObject(root, "overtake_stage", snap.overtake_stage);
    cJSON_AddNumberToObject(root, "overtake_calls", (double)snap.overtake_calls);
    cJSON_AddNumberToObject(root, "wg_tx_ok", (double)wg_tx_ok);
    cJSON_AddNumberToObject(root, "wg_tx_err_mem", (double)wg_tx_err_mem);
    cJSON_AddNumberToObject(root, "wg_tx_err_out", (double)wg_tx_err_out);
    cJSON_AddNumberToObject(root, "wg_tx_last_err", (double)wg_tx_last_err);
#if LWIP_STATS
    cJSON_AddNumberToObject(root, "lwip_tcp_xmit", (double)lwip_stats.tcp.xmit);
    cJSON_AddNumberToObject(root, "lwip_tcp_err", (double)lwip_stats.tcp.err);
    cJSON_AddNumberToObject(root, "lwip_tcp_memerr", (double)lwip_stats.tcp.memerr);
    cJSON_AddNumberToObject(root, "lwip_link_drop", (double)lwip_stats.link.drop);
    cJSON_AddNumberToObject(root, "lwip_link_memerr", (double)lwip_stats.link.memerr);
#endif
    cJSON_AddNumberToObject(root, "free_int_kb", (double)snap.free_internal_kb);
    cJSON_AddNumberToObject(root, "min_free_int_kb", (double)min_free_int_kb);
    cJSON_AddNumberToObject(root, "largest_free_int_b",
                            (double)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    cJSON_AddNumberToObject(root, "free_dma_b", (double)free_dma_b);
    cJSON_AddNumberToObject(root, "min_dma_b", (double)min_dma_b);
    cJSON_AddNumberToObject(root, "largest_dma_b", (double)largest_dma_b);
    arc_gfx_stats_t gfx;
    arc_gfx_get_stats(&gfx);
    cJSON_AddNumberToObject(root, "gfx_ms_avg", gfx.avg_ms_x10 / 10.0);
    cJSON_AddNumberToObject(root, "gfx_ms_max", gfx.max_ms_x10 / 10.0);
    cJSON_AddNumberToObject(root, "gfx_step_ms", gfx.step_ms_x10 / 10.0);
    cJSON_AddNumberToObject(root, "gfx_col_ms", gfx.collect_ms_x10 / 10.0);
    cJSON_AddNumberToObject(root, "gfx_swp_ms", gfx.sweep_ms_x10 / 10.0);
    cJSON_AddNumberToObject(root, "gfx_fps", gfx.fps_x10 / 10.0);
    cJSON_AddNumberToObject(root, "gfx_busy_ms", gfx.busy_ms_x10 / 10.0);
    cJSON_AddNumberToObject(root, "gfx_min_fps", gfx.min_fps_x10 / 10.0);
    cJSON_AddNumberToObject(root, "gfx_light", gfx.light_detail);
    arc_ui_display_stats_t display;
    arc_ui_get_display_stats(&display);
    cJSON_AddNumberToObject(root, "lvgl_core", display.lvgl_core);
    cJSON_AddNumberToObject(root, "lv_refr_ms", display.refresh_ms_x10 / 10.0);
    cJSON_AddNumberToObject(root, "lv_wait_ms", display.flush_wait_ms_x10 / 10.0);
    cJSON_AddNumberToObject(root, "gfx_px", (double)gfx.last_px);
    cJSON_AddNumberToObject(root, "gfx_hg", (double)gfx.halo_gain_pct);
    cJSON_AddNumberToObject(root, "alloc_fail_cnt", (double)alloc_fail_cnt);
    if (alloc_fail_cnt > 0) {
        cJSON_AddNumberToObject(root, "alloc_fail_size", (double)atomic_load(&s_alloc_fail_size));
        cJSON_AddNumberToObject(root, "alloc_fail_caps", (double)atomic_load(&s_alloc_fail_caps));
    }
    cJSON_AddNumberToObject(root, "free_psram_kb", (double)snap.free_psram_kb);
    cJSON_AddBoolToObject(root, "batt_present", snap.battery_present);
    cJSON_AddNumberToObject(root, "batt_pct", (double)snap.battery_percent);
    cJSON_AddNumberToObject(root, "batt_mv", (double)snap.battery_mv);
    cJSON_AddNumberToObject(root, "batt_ma", (double)snap.battery_ma);
    cJSON_AddNumberToObject(root, "batt_age_s", (double)arc_power_batt_age_s());
    cJSON_AddBoolToObject(root, "usb_mounted", usb.mounted);
    cJSON_AddBoolToObject(root, "usb_suspended", usb.suspended);
    cJSON_AddBoolToObject(root, "usb_ready", usb.ready);
    cJSON_AddBoolToObject(root, "usb_soft_off", usb.soft_disconnected);
    cJSON_AddBoolToObject(root, "pm_usb_hold", arc_power_is_usb_held());
    cJSON_AddBoolToObject(root, "auto_sleep_inhibited", arc_power_auto_sleep_inhibited());
    cJSON_AddBoolToObject(root, "standby", arc_state_is_standby());
    cJSON_AddBoolToObject(root, "voice_warm", snap.voice_paused);
    cJSON_AddBoolToObject(root, "busy",
                          arc_voice_is_busy(&snap) || snap.overtake_state == ARC_OVERTAKE_PAIRED ||
                              atomic_load(&s_busy));
    cJSON *stack_hwm = cJSON_AddObjectToObject(root, "stack_hwm");
    if (stack_hwm) {
        add_stack_hwm(stack_hwm, "arc_ota", NULL);
        for (size_t i = 0; i < sizeof(HEALTH_STACK_TASKS) / sizeof(HEALTH_STACK_TASKS[0]); ++i) {
            TaskHandle_t task = xTaskGetHandle(HEALTH_STACK_TASKS[i]);
            if (task) {
                add_stack_hwm(stack_hwm, HEALTH_STACK_TASKS[i], task);
            }
        }
        uint32_t ws_hwm = arc_voice_ws_stack_hwm();
        if (ws_hwm > 0) {
            cJSON_AddNumberToObject(stack_hwm, "arc_ws", (double)ws_hwm);
        }
    }

    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body) {
        return send_json(req, "500 Internal Server Error", "{\"error\":\"oom\"}");
    }
    esp_err_t ret = send_json(req, "200 OK", body);
    cJSON_free(body);
    return ret;
}

static esp_err_t logs_handler(httpd_req_t *req)
{
    if (!request_is_authorized(req)) {
        return send_json(req, "403 Forbidden", "{\"error\":\"forbidden\"}");
    }
    if (!s_log_ring) {
        httpd_resp_set_type(req, "text/plain");
        return httpd_resp_sendstr(req, "(log ring unavailable)\n");
    }
    char query[32] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        if (strstr(query, "pm=1") != NULL) {
            char *pm_buf = NULL;
            size_t pm_len = 0;
            FILE *f = open_memstream(&pm_buf, &pm_len);
            if (!f) {
                return send_json(req, "500 Internal Server Error", "{\"error\":\"oom\"}");
            }
#if CONFIG_PM_ENABLE
            fprintf(f, "=== PM LOCKS ===\n");
            (void)esp_pm_dump_locks(f);
#else
            fprintf(f, "=== PM DISABLED ===\n");
#endif
            fprintf(f, "\n=== ESP TIMERS ===\n");
            (void)esp_timer_dump(f);
            fclose(f);
            httpd_resp_set_status(req, "200 OK");
            httpd_resp_set_type(req, "text/plain");
            esp_err_t ret = httpd_resp_send(req, pm_buf ? pm_buf : "", (ssize_t)pm_len);
            free(pm_buf);
            return ret;
        }
        if (strstr(query, "wifi=1") != NULL) {
            (void)esp_wifi_statis_dump(WIFI_STATIS_BUFFER | WIFI_STATIS_RXTX);
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
    char *copy = (char *)heap_caps_malloc(LOG_RING_BYTES + 1U, ARC_PSRAM_CAPS);
    if (!copy) {
        return send_json(req, "500 Internal Server Error", "{\"error\":\"oom\"}");
    }
    size_t len = 0;
    taskENTER_CRITICAL(&s_log_mux);
    len = s_log_used;
    if (len > 0) {
        size_t start = (s_log_head + LOG_RING_BYTES - len) % LOG_RING_BYTES;
        size_t first = LOG_RING_BYTES - start;
        if (first > len) {
            first = len;
        }
        memcpy(copy, s_log_ring + start, first);
        if (len > first) {
            memcpy(copy + first, s_log_ring, len - first);
        }
    }
    taskEXIT_CRITICAL(&s_log_mux);
    copy[len] = '\0';

    httpd_resp_set_status(req, "200 OK");
    httpd_resp_set_type(req, "text/plain");
    esp_err_t ret = httpd_resp_send(req, copy, (ssize_t)len);
    free(copy);
    return ret;
}

static esp_err_t standby_post_handler(httpd_req_t *req)
{
    if (!request_is_authorized(req)) {
        return send_json(req, "403 Forbidden", "{\"error\":\"forbidden\"}");
    }
    char query[32] = {0};
    bool wake = false;
    bool voice = false;
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        wake = strstr(query, "wake=1") != NULL;
        voice = strstr(query, "voice=1") != NULL;
    }
    if (wake) {
        arc_power_request_wake(voice);
        return send_json(req, "200 OK", "{\"action\":\"wake\"}");
    }
    arc_power_request_standby();
    return send_json(req, "200 OK", "{\"action\":\"standby\"}");
}

/* Opens an overtake procedure USB window: keep USB attached and clocked in standby, and reattach a stuck link. */
static esp_err_t overtake_post_handler(httpd_req_t *req)
{
    if (!request_is_authorized(req)) {
        return send_json(req, "403 Forbidden", "{\"error\":\"forbidden\"}");
    }
    arc_power_request_overtake_usb_window();
    char resp[48];
    snprintf(resp, sizeof(resp), "{\"action\":\"overtake_usb\",\"window_s\":%u}",
             (unsigned)(OVERTAKE_USB_DEFAULT_WINDOW_MS / 1000U));
    return send_json(req, "200 OK", resp);
}

static esp_err_t ota_post_handler(httpd_req_t *req)
{
    if (!request_is_authorized(req)) {
        return send_json(req, "403 Forbidden", "{\"error\":\"forbidden\"}");
    }

    char expected_sha[72] = {0};
    if (httpd_req_get_hdr_value_str(req, "X-Arc-Sha256", expected_sha, sizeof(expected_sha)) != ESP_OK ||
        !arc_is_lower_hex(expected_sha, 64)) {
        return send_json(req, "400 Bad Request", "{\"error\":\"missing or invalid X-Arc-Sha256\"}");
    }

    arc_telemetry_t snap;
    arc_state_snapshot(&snap);
    if (arc_voice_is_busy(&snap) || snap.overtake_state == ARC_OVERTAKE_PAIRED) {
        return send_json(req, "409 Conflict", "{\"error\":\"device busy with voice or overtake\"}");
    }

    bool expected_false = false;
    if (!atomic_compare_exchange_strong(&s_busy, &expected_false, true)) {
        return send_json(req, "409 Conflict", "{\"error\":\"ota already in progress\"}");
    }

    const esp_partition_t *update = esp_ota_get_next_update_partition(NULL);
    if (!update) {
        atomic_store(&s_busy, false);
        return send_json(req, "500 Internal Server Error", "{\"error\":\"no ota partition\"}");
    }

    const size_t total = req->content_len;
    if (total == 0 || total > update->size) {
        atomic_store(&s_busy, false);
        return send_json(req, "413 Payload Too Large", "{\"error\":\"invalid image size\"}");
    }

    uint8_t *chunk = (uint8_t *)malloc(OTA_CHUNK_BYTES);
    if (!chunk) {
        atomic_store(&s_busy, false);
        return send_json(req, "500 Internal Server Error", "{\"error\":\"out of memory\"}");
    }

    arc_power_wake_sync(false);
    /* Close warm-standby WSS cleanly before OTA so flash streaming has full SRAM and no background WS traffic. */
    arc_state_snapshot(&snap);
    if (snap.voice_paused || snap.voice_connected) {
        arc_action_request_voice_stop();
        for (unsigned w = 0; w < 20U; ++w) {
            vTaskDelay(pdMS_TO_TICKS(100));
            arc_state_snapshot(&snap);
            if (!snap.voice_connected && !snap.voice_paused) {
                break;
            }
        }
    }
    arc_action_request_screen_wake();
    arc_state_set_ota(true, 0, "Preparing flash...");
    ESP_LOGI(TAG, "Starting wireless OTA (%u bytes -> %s)", (unsigned)total, update->label);

    esp_ota_handle_t handle = 0;
    esp_err_t err = esp_ota_begin(update, OTA_WITH_SEQUENTIAL_WRITES, &handle);
    if (err != ESP_OK) {
        free(chunk);
        arc_state_set_ota(false, 0, NULL);
        atomic_store(&s_busy, false);
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
        return send_json(req, "500 Internal Server Error", "{\"error\":\"ota begin failed\"}");
    }

    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    mbedtls_sha256_starts(&sha, 0);

    size_t received = 0;
    uint8_t last_pct = 0;
    unsigned timeouts = 0;
    bool ok = true;
    const char *fail_status = "500 Internal Server Error";
    const char *fail_msg = "{\"error\":\"write failed\"}";

    while (received < total) {
        size_t to_read = total - received;
        if (to_read > OTA_CHUNK_BYTES) {
            to_read = OTA_CHUNK_BYTES;
        }
        int n = httpd_req_recv(req, (char *)chunk, to_read);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts <= 2U) {
                continue;
            }
            ok = false;
            fail_status = "408 Request Timeout";
            fail_msg = "{\"error\":\"stream timed out\"}";
            break;
        }
        timeouts = 0;
        if (n <= 0) {
            ok = false;
            fail_status = "408 Request Timeout";
            fail_msg = "{\"error\":\"stream interrupted\"}";
            break;
        }
        if (received == 0 && chunk[0] != 0xE9U) {
            ok = false;
            fail_status = "400 Bad Request";
            fail_msg = "{\"error\":\"invalid ESP32 image magic\"}";
            break;
        }
        mbedtls_sha256_update(&sha, chunk, (size_t)n);
        err = esp_ota_write(handle, chunk, (size_t)n);
        if (err != ESP_OK) {
            ok = false;
            ESP_LOGE(TAG, "esp_ota_write failed: %s", esp_err_to_name(err));
            break;
        }
        received += (size_t)n;
        uint8_t pct = (uint8_t)((received * 100ULL) / total);
        if (pct >= last_pct + 2U || received == total) {
            last_pct = pct;
            arc_state_set_ota(true, pct, "Streaming...");
        }
    }

    uint8_t digest[32] = {0};
    mbedtls_sha256_finish(&sha, digest);
    mbedtls_sha256_free(&sha);
    free(chunk);

    if (ok) {
        char actual_sha[65];
        arc_bytes_to_lower_hex(digest, sizeof(digest), actual_sha);
        if (!arc_ct_equals(actual_sha, expected_sha, 64)) {
            ok = false;
            fail_status = "400 Bad Request";
            fail_msg = "{\"error\":\"sha256 mismatch\"}";
            ESP_LOGE(TAG, "OTA SHA-256 mismatch");
        }
    }

    if (!ok) {
        (void)esp_ota_abort(handle);
        arc_state_set_ota(false, 0, NULL);
        atomic_store(&s_busy, false);
        return send_json(req, fail_status, fail_msg);
    }

    arc_state_set_ota(true, 100, "Verifying...");
    err = esp_ota_end(handle);
    if (err != ESP_OK) {
        arc_state_set_ota(false, 0, NULL);
        atomic_store(&s_busy, false);
        ESP_LOGE(TAG, "esp_ota_end failed: %s", esp_err_to_name(err));
        return send_json(req, "400 Bad Request", "{\"error\":\"image validation failed\"}");
    }

    err = esp_ota_set_boot_partition(update);
    if (err != ESP_OK) {
        arc_state_set_ota(false, 0, NULL);
        atomic_store(&s_busy, false);
        ESP_LOGE(TAG, "esp_ota_set_boot_partition failed: %s", esp_err_to_name(err));
        return send_json(req, "500 Internal Server Error", "{\"error\":\"set boot partition failed\"}");
    }

    arc_state_set_ota(true, 100, "Rebooting...");
    ESP_LOGI(TAG, "Wireless OTA verified -> rebooting into %s", update->label);

    char resp[128];
    snprintf(resp, sizeof(resp), "{\"status\":\"ok\",\"partition\":\"%s\",\"rebooting\":true}", update->label);
    esp_err_t send_err = send_json(req, "200 OK", resp);
    schedule_reboot();
    return send_err;
}

esp_err_t arc_ota_start(const arc_provisioning_t *provisioning)
{
    if (!provisioning || !provisioning->control_host[0] || !provisioning->overtake_token[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_server) {
        return ESP_OK;
    }

    struct in_addr allowed = {0};
    if (inet_pton(AF_INET, provisioning->control_host, &allowed) != 1) {
        ESP_LOGW(TAG, "OTA disabled: control_host is not numeric IPv4 (%s)", provisioning->control_host);
        return ESP_ERR_INVALID_ARG;
    }
    s_allowed_ip_be = allowed.s_addr;
    strlcpy(s_token, provisioning->overtake_token, sizeof(s_token));

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = ARC_OTA_PORT;
    cfg.stack_size = OTA_STACK_BYTES;
    cfg.task_priority = 4;
    cfg.max_open_sockets = 2;
    cfg.recv_wait_timeout = OTA_RECV_TIMEOUT_S;
    cfg.send_wait_timeout = 10;
    cfg.lru_purge_enable = true;

    esp_err_t err = httpd_start(&s_server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        s_server = NULL;
        return err;
    }

    const httpd_uri_t health_uri = {
        .uri = "/health",
        .method = HTTP_GET,
        .handler = health_handler,
        .user_ctx = NULL,
    };
    const httpd_uri_t logs_uri = {
        .uri = "/logs",
        .method = HTTP_GET,
        .handler = logs_handler,
        .user_ctx = NULL,
    };
    const httpd_uri_t ota_uri = {
        .uri = "/ota",
        .method = HTTP_POST,
        .handler = ota_post_handler,
        .user_ctx = NULL,
    };
    const httpd_uri_t standby_uri = {
        .uri = "/standby",
        .method = HTTP_POST,
        .handler = standby_post_handler,
        .user_ctx = NULL,
    };
    const httpd_uri_t overtake_uri = {
        .uri = "/overtake",
        .method = HTTP_POST,
        .handler = overtake_post_handler,
        .user_ctx = NULL,
    };
    (void)httpd_register_uri_handler(s_server, &health_uri);
    (void)httpd_register_uri_handler(s_server, &logs_uri);
    (void)httpd_register_uri_handler(s_server, &ota_uri);
    (void)httpd_register_uri_handler(s_server, &standby_uri);
    (void)httpd_register_uri_handler(s_server, &overtake_uri);

    ESP_LOGI(TAG, "Wireless OTA server ready on :%u (allowed peer %s)",
             (unsigned)ARC_OTA_PORT, provisioning->control_host);
    return ESP_OK;
}

void arc_ota_stop(void)
{
    if (s_server) {
        (void)httpd_stop(s_server);
        s_server = NULL;
    }
}

void arc_ota_confirm_running_app(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (!running) {
        return;
    }
    esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
    if (esp_ota_get_state_partition(running, &state) == ESP_OK && state == ESP_OTA_IMG_PENDING_VERIFY) {
        esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "Confirmed OTA partition %s as valid", running->label);
        } else {
            ESP_LOGW(TAG, "Failed to confirm OTA partition: %s", esp_err_to_name(err));
        }
    }
}
