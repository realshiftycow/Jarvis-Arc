#include "arc.h"
#include "arc_state.h"
#include "arc_util.h"

#include <errno.h>
#include <math.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#include "cJSON.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "tinyusb_default_config.h"

#define CONTROL_TASK_STACK 8192
/* Stay below TinyUSB (5), voice_task (5), and arc_ws (6) so overtake procedure bulk I/O never
 * preempts TinyUSB RX completion or starves live audio. */
#define CONTROL_TASK_PRIORITY 4
_Static_assert(CONTROL_TASK_PRIORITY < TINYUSB_DEFAULT_TASK_PRIO,
               "CDC reader must not preempt TinyUSB");
#define CONTROL_RETRY_MS 2000U
#define CONNECT_TIMEOUT_MS 5000U
#define HELPER_HELLO_LIMIT 512U
#define HELPER_HELLO_TIMEOUT_MS 60000U
#define START_WAIT_TIMEOUT_MS 30000U
#define SESSION_TIMEOUT_MS (4U * 60U * 60U * 1000U)
#define POLL_SLICE_MS 250U
#define TOOL_RESULT_TIMEOUT_MS 40000U
#define STREAM_CHUNK_BYTES 4096U
#define STREAM_CHUNK_VOICE_LIVE_BYTES 2048U
#define STREAM_VOICE_PACE_MS 2U
#define STREAM_TIMING_MIN_BYTES 1024U
#define START_LINE_BYTES 256U
#define US_PER_MS 1000LL
#define CALL_OK_FORMAT "Overtake procedure call ok: tx=%d rx=%lu (%lu ms)"

typedef struct {
    char node[ARC_NODE_LEN];
    const arc_provisioning_t *provisioning; /* Caller-owned, immutable for the task's lifetime. */
} control_context_t;

typedef struct {
    uint32_t rx_bytes;
    bool voice_live;
    int64_t header_us;
    int64_t cdc_us;
    int64_t send_us;
    int64_t max_send_us;
    int64_t pace_us;
    arc_usb_read_stats_t cdc;
} helper_result_stats_t;

static const char *TAG = "overtake";
static TaskHandle_t s_overtake_task;

void arc_overtake_notify(void)
{
    if (s_overtake_task) {
        xTaskNotifyGive(s_overtake_task);
    }
}

static bool send_all(int socket_fd, const void *data, size_t length)
{
    const uint8_t *cursor = (const uint8_t *)data;
    while (length > 0) {
        int sent = send(socket_fd, cursor, length, 0);
        if (sent <= 0) {
            return false;
        }
        cursor += sent;
        length -= (size_t)sent;
    }
    return true;
}

/* Reads one '\n'-terminated line into buffer and NUL-terminates it. Each wakeup peeks what is
 * buffered and consumes only up to and including the first '\n', so the next message stays queued.
 * Returns the line length including '\n'; -1 on EOF, socket error, timeout or a line that does not
 * fit in size - 1 bytes; -2 on user abort; -3 when require_usb and the USB host is gone. */
static int receive_line_interruptible(int socket_fd, char *buffer, size_t size,
                                      uint32_t timeout_ms, bool require_usb)
{
    size_t used = 0;
    int64_t deadline = arc_now_ms() + (int64_t)timeout_ms;
    while (used + 1 < size) {
        if (arc_action_overtake_abort_pending()) {
            return -2;
        }
        if (require_usb && !arc_usb_mounted()) {
            return -3;
        }
        int64_t remaining = deadline - arc_now_ms();
        if (remaining <= 0) {
            return -1;
        }
        uint32_t slice = remaining > (int64_t)POLL_SLICE_MS ? POLL_SLICE_MS : (uint32_t)remaining;
        fd_set read_set;
        FD_ZERO(&read_set);
        FD_SET(socket_fd, &read_set);
        struct timeval tv = {
            .tv_sec = (time_t)(slice / 1000U),
            .tv_usec = (suseconds_t)((slice % 1000U) * 1000U),
        };
        int ready = select(socket_fd + 1, &read_set, NULL, NULL, &tv);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (ready == 0) {
            continue;
        }
        char *cursor = buffer + used;
        int peeked = recv(socket_fd, cursor, size - 1 - used, MSG_PEEK);
        if (peeked == 0) {
            return -1;
        }
        if (peeked < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            return -1;
        }
        const char *newline = memchr(cursor, '\n', (size_t)peeked);
        size_t take = newline ? (size_t)(newline - cursor) + 1U : (size_t)peeked;
        /* Consume exactly the bytes just peeked (already buffered, so this never blocks). */
        size_t drained = 0;
        while (drained < take) {
            int got = recv(socket_fd, cursor + drained, take - drained, 0);
            if (got < 0 && errno == EINTR) {
                continue;
            }
            if (got <= 0) {
                return -1;
            }
            drained += (size_t)got;
        }
        used += take;
        if (newline) {
            buffer[used] = '\0';
            return (int)used;
        }
    }
    return -1;
}

static int connect_controller(const arc_provisioning_t *provisioning)
{
    char port[6];
    snprintf(port, sizeof(port), "%u", provisioning->control_port);
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM};
    struct addrinfo *addresses = NULL;
    if (getaddrinfo(provisioning->control_host, port, &hints, &addresses) != 0 || !addresses) {
        return -1;
    }

    int connected = -1;
    for (const struct addrinfo *addr = addresses; addr; addr = addr->ai_next) {
        int sock = socket(addr->ai_family, addr->ai_socktype, addr->ai_protocol);
        if (sock < 0) {
            continue;
        }
        int flags = fcntl(sock, F_GETFL, 0);
        if (flags >= 0) {
            (void)fcntl(sock, F_SETFL, flags | O_NONBLOCK);
        }
        int rc = connect(sock, addr->ai_addr, addr->ai_addrlen);
        if (rc < 0 && errno == EINPROGRESS) {
            int64_t deadline = arc_now_ms() + (int64_t)CONNECT_TIMEOUT_MS;
            while (arc_now_ms() < deadline) {
                if (arc_action_overtake_abort_pending()) {
                    rc = -1;
                    break;
                }
                fd_set write_set;
                FD_ZERO(&write_set);
                FD_SET(sock, &write_set);
                struct timeval tv = {.tv_sec = 0, .tv_usec = POLL_SLICE_MS * 1000U};
                int sel = select(sock + 1, NULL, &write_set, NULL, &tv);
                if (sel > 0) {
                    int so_err = 0;
                    socklen_t len = sizeof(so_err);
                    if (getsockopt(sock, SOL_SOCKET, SO_ERROR, &so_err, &len) == 0 && so_err == 0) {
                        rc = 0;
                    } else {
                        rc = -1;
                    }
                    break;
                }
                if (sel < 0) {
                    rc = -1;
                    break;
                }
            }
        }
        if (rc == 0) {
            if (flags >= 0) {
                (void)fcntl(sock, F_SETFL, flags & ~O_NONBLOCK);
            }
            int one = 1;
            (void)setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            struct timeval send_tv = {.tv_sec = 10, .tv_usec = 0};
            (void)setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &send_tv, sizeof(send_tv));
            connected = sock;
            break;
        }
        close(sock);
    }
    freeaddrinfo(addresses);
    return connected;
}

static bool send_device_hello(int controller, const control_context_t *context)
{
    cJSON *message = cJSON_CreateObject();
    if (!message) {
        return false;
    }
    cJSON_AddStringToObject(message, "type", "device");
    cJSON_AddNumberToObject(message, "version", 2);
    cJSON_AddBoolToObject(message, "activity", true);
    cJSON_AddStringToObject(message, "node", context->node);
    cJSON_AddStringToObject(message, "token", context->provisioning->overtake_token);
    char *line = cJSON_PrintUnformatted(message);
    cJSON_Delete(message);
    if (!line) {
        return false;
    }
    bool sent = send_all(controller, line, strlen(line)) && send_all(controller, "\n", 1);
    cJSON_free(line);
    return sent;
}

static void send_failure(int controller, const char *stage, int code)
{
    cJSON *message = cJSON_CreateObject();
    if (!message) {
        return;
    }
    cJSON_AddStringToObject(message, "type", "failure");
    cJSON_AddStringToObject(message, "stage", (stage && stage[0]) ? stage : "unknown");
    cJSON_AddNumberToObject(message, "code", code);
    char *line = cJSON_PrintUnformatted(message);
    cJSON_Delete(message);
    if (line) {
        (void)send_all(controller, line, strlen(line));
        (void)send_all(controller, "\n", 1);
        cJSON_free(line);
    }
}

static bool wait_for_start(int controller, char nonce[ARC_NONCE_LEN])
{
    char line[START_LINE_BYTES];
    for (;;) {
        if (receive_line_interruptible(controller, line, sizeof(line), START_WAIT_TIMEOUT_MS, false) <= 0) {
            return false;
        }
        cJSON *message = cJSON_Parse(line);
        if (!message) {
            return false;
        }
        const cJSON *type = cJSON_GetObjectItemCaseSensitive(message, "type");
        if (cJSON_IsString(type) && strcmp(type->valuestring, "ping") == 0) {
            cJSON_Delete(message);
            if (!send_all(controller, "{\"type\":\"pong\"}\n", 16)) {
                return false;
            }
            continue;
        }
        const cJSON *candidate = cJSON_GetObjectItemCaseSensitive(message, "nonce");
        bool valid = cJSON_IsString(type) &&
                     strcmp(type->valuestring, "start") == 0 &&
                     cJSON_IsString(candidate) &&
                     arc_is_lower_hex(candidate->valuestring, ARC_NONCE_LEN - 1);
        if (valid) {
            strlcpy(nonce, candidate->valuestring, ARC_NONCE_LEN);
        }
        cJSON_Delete(message);
        return valid;
    }
}

static bool validate_helper_hello(const char *raw, const char *expected_nonce,
                                  char *label_out, size_t label_size)
{
    cJSON *message = cJSON_Parse(raw);
    if (!message) {
        return false;
    }
    const cJSON *type = cJSON_GetObjectItemCaseSensitive(message, "type");
    const cJSON *version = cJSON_GetObjectItemCaseSensitive(message, "version");
    const cJSON *nonce = cJSON_GetObjectItemCaseSensitive(message, "nonce");
    const cJSON *label = cJSON_GetObjectItemCaseSensitive(message, "label");
    bool valid = cJSON_IsString(type) &&
                 cJSON_IsNumber(version) &&
                 cJSON_IsString(nonce) &&
                 cJSON_IsString(label) &&
                 arc_validate_helper_hello_fields(type->valuestring, version->valueint,
                                                  nonce->valuestring, expected_nonce,
                                                  label->valuestring);
    if (valid && label_out && label_size > 0) {
        arc_sanitize_text(label_out, label_size, (const uint8_t *)label->valuestring, strlen(label->valuestring));
    }
    cJSON_Delete(message);
    return valid;
}

static bool is_act_subaction(const char *type)
{
    return type && (strcasecmp(type, "Click") == 0 ||
                    strcasecmp(type, "Type") == 0 ||
                    strcasecmp(type, "Shortcut") == 0 ||
                    strcasecmp(type, "Scroll") == 0);
}

static uint32_t json_u32(const cJSON *object, const char *key)
{
    const double value = cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(object, key));
    if (!isfinite(value) || value <= 0) {
        return 0;
    }
    return (uint32_t)fmin(UINT32_MAX, value);
}

static arc_overtake_tool_kind_t summarize_call(const cJSON *call, char *label, size_t label_size,
                                               char *arg, size_t arg_size, arc_overtake_motion_t *motion)
{
    const char *tool = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(call, "tool"));
    const cJSON *arguments = cJSON_GetObjectItemCaseSensitive(call, "arguments");
    const cJSON *source = arguments;
    size_t batch_count = 0;
    bool in_act = false;
    if (tool && strcasecmp(tool, "Act") == 0) {
        in_act = true;
        source = NULL;
        const cJSON *actions = cJSON_GetObjectItemCaseSensitive(arguments, "actions");
        if (cJSON_IsArray(actions)) {
            int count = cJSON_GetArraySize(actions);
            if (count > 0) {
                batch_count = (size_t)count;
                const cJSON *first = cJSON_GetArrayItem(actions, 0);
                const char *first_type = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(first, "type"));
                if (is_act_subaction(first_type)) {
                    tool = first_type;
                    source = first;
                }
            }
        }
    }
    const cJSON *loc = cJSON_GetObjectItemCaseSensitive(source, "loc");
    const cJSON *x = cJSON_GetArrayItem(loc, 0);
    const cJSON *y = cJSON_GetArrayItem(loc, 1);
    const cJSON *wheel = cJSON_GetObjectItemCaseSensitive(source, "wheel_times");
    const arc_overtake_arguments_t decoded = {
        .command = in_act ? NULL : cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(source, "command")),
        .text = in_act ? NULL : cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(source, "text")),
        .name = in_act ? NULL : cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(source, "name")),
        .shortcut = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(source, "shortcut")),
        .direction = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(source, "direction")),
        .x = cJSON_IsArray(loc) ? cJSON_GetNumberValue(x) : NAN,
        .y = cJSON_IsArray(loc) ? cJSON_GetNumberValue(y) : NAN,
        .wheel_times = cJSON_GetNumberValue(wheel),
        .batch_count = batch_count ? batch_count : json_u32(call, "batch_count"),
        .screen_w = cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(call, "screen_w")),
        .screen_h = cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(call, "screen_h")),
    };
    return arc_describe_overtake_call(tool, &decoded, label, label_size, arg, arg_size, motion);
}

static bool send_helper_result_bytes(int controller, const void *data, size_t length,
                                     helper_result_stats_t *stats)
{
    int64_t start_us = esp_timer_get_time();
    bool ok = send_all(controller, data, length);
    int64_t elapsed_us = esp_timer_get_time() - start_us;
    stats->send_us += elapsed_us;
    if (elapsed_us > stats->max_send_us) {
        stats->max_send_us = elapsed_us;
    }
    return ok;
}

static bool forward_helper_result(int controller, uint8_t *chunk_buf, size_t chunk_cap,
                                  helper_result_stats_t *stats)
{
    int64_t header_start_us = esp_timer_get_time();
    uint32_t length = 0;
    if (arc_usb_read_frame_length(&length, TOOL_RESULT_TIMEOUT_MS) != ESP_OK ||
        length == 0 || length > ARC_HELPER_RESULT_LIMIT) {
        return false;
    }
    stats->header_us = esp_timer_get_time() - header_start_us;
    uint8_t len_le[4];
    arc_encode_u32_le(len_le, length);
    if (!send_helper_result_bytes(controller, len_le, sizeof(len_le), stats)) {
        return false;
    }
    uint32_t remaining = length;
    while (remaining > 0) {
        bool voice_live = arc_state_is_voice_live();
        stats->voice_live |= voice_live;
        size_t max_chunk = voice_live && chunk_cap > STREAM_CHUNK_VOICE_LIVE_BYTES
                               ? STREAM_CHUNK_VOICE_LIVE_BYTES
                               : chunk_cap;
        size_t chunk = remaining < max_chunk ? (size_t)remaining : max_chunk;
        int64_t read_start_us = esp_timer_get_time();
        if (arc_usb_read_exact_with_stats(chunk_buf, chunk, TOOL_RESULT_TIMEOUT_MS, &stats->cdc) != ESP_OK) {
            return false;
        }
        stats->cdc_us += esp_timer_get_time() - read_start_us;
        stats->rx_bytes += (uint32_t)chunk;
        if (!send_helper_result_bytes(controller, chunk_buf, chunk, stats)) {
            return false;
        }
        remaining -= (uint32_t)chunk;
        if (voice_live && remaining > 0) {
            /* Leave Wi-Fi TX buffers and CPU headroom for 40 ms Voice capture frames. */
            int64_t pace_start_us = esp_timer_get_time();
            vTaskDelay(pdMS_TO_TICKS(STREAM_VOICE_PACE_MS));
            stats->pace_us += esp_timer_get_time() - pace_start_us;
        }
    }
    return true;
}

static void proxy_session(int controller)
{
    char *call = (char *)arc_malloc_psram_or_ram(ARC_CONTROL_LINE_LIMIT + 2);
    uint8_t *stream = (uint8_t *)arc_malloc_psram_or_ram(STREAM_CHUNK_BYTES);
    if (!call || !stream) {
        free(call);
        free(stream);
        return;
    }

    int64_t deadline = arc_now_ms() + (int64_t)SESSION_TIMEOUT_MS;
    while (arc_now_ms() < deadline) {
        int64_t remaining = deadline - arc_now_ms();
        if (remaining <= 0) {
            break;
        }
        int length = receive_line_interruptible(controller, call, ARC_CONTROL_LINE_LIMIT + 2,
                                                (uint32_t)remaining, true);
        if (length <= 0) {
            ESP_LOGI(TAG, "Overtake procedure proxy loop exit (rc=%d)", length);
            break;
        }
        while (length > 0 && (call[length - 1] == '\n' || call[length - 1] == '\r')) {
            --length;
        }
        if (length == 0 || (size_t)length > ARC_CONTROL_LINE_LIMIT) {
            break;
        }
        char label[sizeof(((arc_telemetry_t *)0)->overtake_tool_label)];
        char arg[sizeof(((arc_telemetry_t *)0)->overtake_tool_arg)];
        cJSON *parsed = cJSON_ParseWithLength(call, (size_t)length);
        if (!parsed || !cJSON_IsObject(parsed)) {
            ESP_LOGW(TAG, "Ignoring invalid overtake JSON frame (len=%d)", length);
            cJSON_Delete(parsed);
            continue;
        }
        const char *type = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(parsed, "type"));
        arc_overtake_motion_t motion;
        arc_overtake_tool_kind_t kind = summarize_call(parsed, label, sizeof(label), arg, sizeof(arg), &motion);
        if (type && strcmp(type, "activity") == 0) {
            const bool ok = !cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(parsed, "ok"));
            const uint32_t rx_bytes = json_u32(parsed, "rx_bytes");
            const uint32_t rtt_ms = json_u32(parsed, "rtt_ms");
            arc_state_overtake_call_pulse(kind, label, arg, motion, ok, rx_bytes, rtt_ms);
            cJSON_Delete(parsed);
            continue;
        }
        cJSON_Delete(parsed);

        int64_t call_start = arc_now_ms();
        arc_state_overtake_call_begin(kind, label, arg, motion);
        helper_result_stats_t stats = {0};
        bool ok = arc_usb_write_frame(call, (size_t)length) == ESP_OK &&
                  forward_helper_result(controller, stream, STREAM_CHUNK_BYTES, &stats);
        uint32_t rtt_ms = (uint32_t)(arc_now_ms() - call_start);
        arc_state_overtake_call_end(ok, stats.rx_bytes, rtt_ms);
        if (!ok) {
            ESP_LOGW(TAG, "Overtake procedure call proxy failed after %lu ms (tx=%d)",
                     (unsigned long)rtt_ms, length);
            break;
        }
        if (stats.rx_bytes >= STREAM_TIMING_MIN_BYTES) {
            ESP_LOGI(TAG, CALL_OK_FORMAT " hdr_ms=%lu cdc_ms=%lu empty=%lu max_empty_ms=%lu"
                          " send_ms=%lu max_send_ms=%lu pace_ms=%lu voice=%d",
                     length, (unsigned long)stats.rx_bytes, (unsigned long)rtt_ms,
                     (unsigned long)(stats.header_us / US_PER_MS), (unsigned long)(stats.cdc_us / US_PER_MS),
                     (unsigned long)stats.cdc.empty_polls, (unsigned long)(stats.cdc.max_empty_us / US_PER_MS),
                     (unsigned long)(stats.send_us / US_PER_MS), (unsigned long)(stats.max_send_us / US_PER_MS),
                     (unsigned long)(stats.pace_us / US_PER_MS), stats.voice_live);
        } else {
            ESP_LOGI(TAG, CALL_OK_FORMAT, length, (unsigned long)stats.rx_bytes, (unsigned long)rtt_ms);
        }
    }

    free(stream);
    free(call);
}

static void close_session(int controller, bool helper_active)
{
    if (helper_active) {
        arc_usb_end_helper();
    }
    if (controller >= 0) {
        shutdown(controller, SHUT_RDWR);
        close(controller);
    }
}

static void sleep_interruptible_ms(uint32_t total_ms)
{
    if (arc_action_consume_overtake_retry()) {
        return;
    }
    (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(total_ms));
    (void)arc_action_consume_overtake_retry();
}

static void control_task(void *argument)
{
    control_context_t *context = (control_context_t *)argument;
    for (;;) {
        (void)arc_action_consume_overtake_abort();
        if (!arc_usb_ready()) {
            /* Do not dial :50101 or wake Wi-Fi without a host that can talk to us (unplugged, PC
             * suspended, or soft-disconnected). "no_usb" keeps /health distinct from "standby". */
            arc_state_set_overtake(ARC_OVERTAKE_IDLE, "no_usb", "", NULL, 0);
            sleep_interruptible_ms(30000);
            continue;
        }
        if (!arc_tunnel_is_up() || arc_tunnel_restore_route() != ESP_OK) {
            arc_state_set_overtake(ARC_OVERTAKE_IDLE, "wait_wg", "", NULL, 0);
            sleep_interruptible_ms(2000);
            continue;
        }

        arc_state_set_overtake(ARC_OVERTAKE_CONNECTING, "dialing", "", NULL, 0);
        int controller = connect_controller(context->provisioning);
        bool helper_active = false;
        if (controller < 0) {
            /* Coordinator only listens while an overtake procedure session is active; stay calm in standby. */
            arc_state_set_overtake(ARC_OVERTAKE_IDLE, "standby", "", NULL, 0);
            sleep_interruptible_ms(CONTROL_RETRY_MS);
            continue;
        }
        ESP_LOGI(TAG, "Connected to overtake procedure coordinator");

        if (!send_device_hello(controller, context)) {
            ESP_LOGW(TAG, "Overtake procedure device hello send failed");
            close_session(controller, helper_active);
            arc_state_set_overtake(ARC_OVERTAKE_IDLE, "standby", "", NULL, 0);
            sleep_interruptible_ms(CONTROL_RETRY_MS);
            continue;
        }

        arc_state_set_overtake(ARC_OVERTAKE_WAITING, "wait_start", "", "", 0);
        char nonce[ARC_NONCE_LEN];
        if (!wait_for_start(controller, nonce)) {
            ESP_LOGW(TAG, "Overtake procedure coordinator sent no valid start");
            close_session(controller, helper_active);
            arc_state_set_overtake(ARC_OVERTAKE_IDLE, "standby", "", NULL, 0);
            sleep_interruptible_ms(CONTROL_RETRY_MS);
            continue;
        }
        /* Wake out of standby (WIFI_PS_NONE, 240 MHz, live HUD) only once a real overtake procedure starts. */
        if (arc_state_is_standby()) {
            arc_power_request_wake(false);
        }

        char stage[32] = {0};
        char err_detail[96] = {0};
        esp_err_t launch_result = arc_usb_launch_helper(nonce, stage, sizeof(stage),
                                                        err_detail, sizeof(err_detail));
        if (launch_result != ESP_OK) {
            ESP_LOGW(TAG, "Windows helper launch failed at %s: %s", stage, err_detail);
            send_failure(controller, stage, (int)launch_result);
            arc_state_set_overtake(ARC_OVERTAKE_ERROR, stage, "", err_detail, 0);
            close_session(controller, helper_active);
            sleep_interruptible_ms(CONTROL_RETRY_MS);
            continue;
        }

        helper_active = true;
        arc_state_set_overtake(ARC_OVERTAKE_LAUNCHING, "helper_hello", NULL, "", 0);
        char hello[HELPER_HELLO_LIMIT];
        esp_err_t hello_result = arc_usb_read_helper_hello(hello, sizeof(hello), HELPER_HELLO_TIMEOUT_MS,
                                                           stage, sizeof(stage),
                                                           err_detail, sizeof(err_detail));
        char pc_label[65] = {0};
        if (hello_result != ESP_OK || !validate_helper_hello(hello, nonce, pc_label, sizeof(pc_label))) {
            const char *fail_stage = (hello_result != ESP_OK && stage[0]) ? stage : "helper_hello";
            const char *fail_msg = (hello_result != ESP_OK && err_detail[0])
                                       ? err_detail
                                       : "Invalid Windows helper announcement";
            ESP_LOGW(TAG, "Helper hello failed at %s: %s", fail_stage, fail_msg);
            send_failure(controller, fail_stage, hello_result != ESP_OK ? (int)hello_result : (int)ESP_ERR_INVALID_RESPONSE);
            arc_state_set_overtake(ARC_OVERTAKE_ERROR, fail_stage, "", fail_msg, 0);
            close_session(controller, helper_active);
            sleep_interruptible_ms(CONTROL_RETRY_MS);
            continue;
        }

        if (!send_all(controller, hello, strlen(hello)) || !send_all(controller, "\n", 1)) {
            close_session(controller, helper_active);
            arc_state_set_overtake(ARC_OVERTAKE_ERROR, "controller", "", "Coordinator disconnected", 0);
            sleep_interruptible_ms(CONTROL_RETRY_MS);
            continue;
        }

        /* Catch a coordinator that already closed the socket while Windows was staging the helper. */
        char peek_byte = 0;
        int peek_rc = recv(controller, &peek_byte, 1, MSG_PEEK | MSG_DONTWAIT);
        if (peek_rc == 0 || (peek_rc < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
            ESP_LOGW(TAG, "Coordinator already closed before overtake procedure paired (%s)", pc_label);
            close_session(controller, helper_active);
            arc_state_set_overtake(ARC_OVERTAKE_IDLE, "ended", "", NULL, 0);
            sleep_interruptible_ms(CONTROL_RETRY_MS);
            continue;
        }

        ESP_LOGI(TAG, "Windows overtake procedure paired: %s", pc_label);
        arc_state_set_overtake(ARC_OVERTAKE_PAIRED, "paired", pc_label, "", 0);
        proxy_session(controller);
        ESP_LOGI(TAG, "Windows overtake procedure session ended");
        close_session(controller, helper_active);
        arc_state_set_overtake(ARC_OVERTAKE_IDLE, "ended", "", NULL, 0);
        sleep_interruptible_ms(CONTROL_RETRY_MS);
    }
}

esp_err_t arc_overtake_start(const char *node, const arc_provisioning_t *provisioning)
{
    if (!node || !provisioning) {
        return ESP_ERR_INVALID_ARG;
    }
    control_context_t *context = (control_context_t *)calloc(1, sizeof(*context));
    if (!context) {
        return ESP_ERR_NO_MEM;
    }
    strlcpy(context->node, node, sizeof(context->node));
    context->provisioning = provisioning;
    BaseType_t created = xTaskCreatePinnedToCoreWithCaps(control_task, "arc_overtake", CONTROL_TASK_STACK,
                                                         context, CONTROL_TASK_PRIORITY, &s_overtake_task,
                                                         ARC_USB_TASK_CORE, ARC_PSRAM_CAPS);
    if (created != pdPASS) {
        free(context);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
