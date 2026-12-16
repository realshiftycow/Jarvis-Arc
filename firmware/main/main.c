#include "arc.h"
#include "arc_ble.h"
#include "arc_ota.h"
#include "arc_state.h"
#include "arc_util.h"

#include <arpa/inet.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include "bsp/esp-bsp.h"
#include "bsp_board_extra.h"
#include "button_gpio.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_pm.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "iot_button.h"
#include "nvs_flash.h"

#define WIFI_PHASE_CHANGED_BIT BIT0
#define WIFI_RETRY_NOW_BIT BIT1
#define WIFI_STA_STARTED_BIT BIT2
#define WIFI_STA_DISCONNECTED_BIT BIT3
#define SNTP_FAST_UDP_TRIES 3U
#define SNTP_FAST_UDP_TIMEOUT_MS 600U
#define SNTP_FALLBACK_TIMEOUT_MS 4000U
#define SNTP_RETRY_DELAY_MS 250U
#define SNTP_MAX_PRE_WG_ATTEMPTS 3U
#define MIN_VALID_EPOCH_S 1735689600LL
#define NTP_EPOCH_OFFSET 2208988800ULL
#define TELEMETRY_POLL_MS 1000U
/* ~1 ms BQ27220 read every 3 s in standby so a USB plug-in re-attaches within one poll. */
#define STANDBY_BATTERY_POLL_MS 3000U
#define BATTERY_POLL_DIVIDER 1U
#define AWAKE_BATTERY_POLL_MS (TELEMETRY_POLL_MS * BATTERY_POLL_DIVIDER)
/* Battery current below this counts as running on battery (charger/USB power reads >= 0). */
#define USB_DISCHARGE_THRESHOLD_MA (-10)
#define USB_DISCHARGE_AWAKE_SAMPLES 2U
#define USB_DISCHARGE_STANDBY_SAMPLES 3U
/* A good non-discharging gauge read proves USB/charger power for this long: >3x both the 1 s awake and
 * 3 s standby polls, so the evidence expires on its own if I2C reads stall. */
#define USB_EXT_POWER_TTL_MS 10000LL
#define MIN_VALID_RTC_YEAR 2025U
#define WIFI_RETRY_BACKOFF_MIN_MS 2000U
#define WIFI_RETRY_BACKOFF_MAX_MS 10000U
#define WIFI_RETRY_BACKOFF_STEP_MS 1000U
#define WIFI_RETRY_STANDBY_MS 60000U
#define WIFI_ATTEMPT_TIMEOUT_MS 15000U
#define WIFI_DISCONNECT_TIMEOUT_MS 1000U
#define WIFI_MONITOR_AWAKE_MS 10000U
#define WIFI_MONITOR_STANDBY_MS 60000U
#define WG_RETRY_AWAKE_MS 500U
#define WG_RETRY_STANDBY_MS 1500U
#define PREFS_NVS_NAMESPACE "arc_prefs"
#define NVS_ERROR_TEXT "NVS error - run provision.py"
#define TELEMETRY_TASK_STACK 5120
#define TELEMETRY_TASK_PRIORITY 3

typedef enum {
    WIFI_PHASE_DISCONNECTED,
    WIFI_PHASE_CONNECTING,
    WIFI_PHASE_ASSOCIATED_WAIT_IP,
    WIFI_PHASE_CONNECTED,
    WIFI_PHASE_DISCONNECTING,
} wifi_phase_t;

static const char *TAG = "arc_main";
static EventGroupHandle_t s_wifi_events;
static _Atomic(wifi_phase_t) s_wifi_phase;
/* The connected monitor may use the wake bit before the next Wi-Fi retry. */
static atomic_bool s_fast_retry_requested;
static arc_provisioning_t s_provisioning;
static char s_node[ARC_NODE_LEN];
static uint32_t s_wifi_reconnects;
static bool s_rtc_ready;

static TaskHandle_t s_telemetry_task;
static SemaphoreHandle_t s_power_lock;
static esp_pm_lock_handle_t s_pm_cpu_lock;
static esp_pm_lock_handle_t s_pm_ls_lock;
static bool s_pm_locks_held;
/* arc_usb_apb keeps BBPLL (and the 48 MHz USB clock) running in Connected Standby. Written only
 * under s_power_lock; atomic so /health can read it lock-free. */
static esp_pm_lock_handle_t s_pm_usb_lock;
static atomic_bool s_usb_hold_active;
/* Updated only by good BQ27220 reads; a failed read must never look like a 0 mA (USB) sample.
 * Telemetry updates the discharge evidence under s_power_lock. */
static atomic_int_fast64_t s_batt_sample_ms;
static uint8_t s_discharge_streak;
static bool s_discharge_confirmed;
static bool s_battery_power_present;
/* External power is assumed until this deadline; zeroed as soon as battery discharge is confirmed. */
static atomic_int_fast64_t s_ext_power_until_ms;
/* POST /overtake: keep the USB clock in standby until this deadline and allow one powered reattach. */
static atomic_int_fast64_t s_overtake_usb_until_ms;
static atomic_bool s_overtake_usb_reattach_req;
static atomic_bool s_standby_req;
static atomic_bool s_wake_req;
static atomic_bool s_wake_voice_req;

static void init_power_management(void)
{
    s_power_lock = xSemaphoreCreateMutex();
#if CONFIG_PM_ENABLE
    esp_pm_config_t pm_cfg = {
        .max_freq_mhz = 240,
        .min_freq_mhz = 40,
        .light_sleep_enable = true,
    };
    esp_err_t err = esp_pm_configure(&pm_cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_pm_configure failed: %s", esp_err_to_name(err));
        return;
    }
    if (esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "arc_awake_cpu", &s_pm_cpu_lock) == ESP_OK &&
        esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "arc_awake_ls", &s_pm_ls_lock) == ESP_OK) {
        (void)esp_pm_lock_acquire(s_pm_cpu_lock);
        (void)esp_pm_lock_acquire(s_pm_ls_lock);
        s_pm_locks_held = true;
        ESP_LOGI(TAG, "Power management ready (240/40 MHz + auto light sleep)");
    }
    if (esp_pm_lock_create(ESP_PM_APB_FREQ_MAX, 0, "arc_usb_apb", &s_pm_usb_lock) != ESP_OK) {
        ESP_LOGW(TAG, "arc_usb_apb lock unavailable; USB may drop in standby");
    }
#endif
}

static void power_set_awake_locks(bool awake)
{
#if CONFIG_PM_ENABLE
    if (!s_pm_cpu_lock || !s_pm_ls_lock) {
        return;
    }
    if (awake && !s_pm_locks_held) {
        (void)esp_pm_lock_acquire(s_pm_cpu_lock);
        (void)esp_pm_lock_acquire(s_pm_ls_lock);
        s_pm_locks_held = true;
    } else if (!awake && s_pm_locks_held) {
        (void)esp_pm_lock_release(s_pm_ls_lock);
        (void)esp_pm_lock_release(s_pm_cpu_lock);
        s_pm_locks_held = false;
    }
#else
    (void)awake;
#endif
}

static void power_set_usb_hold_locked(bool hold)
{
#if CONFIG_PM_ENABLE
    if (!s_pm_usb_lock) {
        return;
    }
    bool held = atomic_load(&s_usb_hold_active);
    if (hold && !held) {
        (void)esp_pm_lock_acquire(s_pm_usb_lock);
        atomic_store(&s_usb_hold_active, true);
    } else if (!hold && held) {
        (void)esp_pm_lock_release(s_pm_usb_lock);
        atomic_store(&s_usb_hold_active, false);
    }
#else
    (void)hold;
#endif
}

/* USB pull-up and clock decisions are separate. A confirmed unplug must release D+ even
 * when the badge is awake or holding the standby clock for an Overtake preparation window. */
static bool battery_discharge_confirmed(void)
{
    return s_discharge_confirmed;
}

static void sync_usb_power_policy_locked(bool in_standby)
{
    /* Consume the request before reading the window: the requester stores the window first. */
    const bool reattach_req = atomic_exchange(&s_overtake_usb_reattach_req, false);
    const bool overtake_window = atomic_load(&s_overtake_usb_until_ms) > arc_now_ms();
    bool ready = arc_usb_ready();
    const bool discharging = battery_discharge_confirmed();

    if (!ready && discharging) {
        /* Detach before the clock can stop. The window can hold the clock with the PHY detached. */
        arc_usb_soft_disconnect();
        ready = arc_usb_ready();
    }
    power_set_usb_hold_locked(in_standby && (overtake_window || ready || !discharging));

    if (!ready && !discharging && s_battery_power_present &&
        atomic_load(&s_ext_power_until_ms) > arc_now_ms()) {
        if (arc_usb_is_soft_disconnected()) {
            arc_usb_soft_connect();
        } else if (reattach_req && overtake_window) {
            arc_usb_soft_reattach();
        }
    }
}

static void record_battery_sample(const bsp_battery_data_t *data, bool in_standby)
{
    const int64_t now = arc_now_ms();
    atomic_store(&s_batt_sample_ms, now);
    if (!data->present || !data->initialized) {
        /* An invalid sample cannot prove plug-in or extend a discharge streak. */
        s_battery_power_present = false;
        s_discharge_streak = 0;
        return;
    }
    /* Instantaneous Current (0x0C) reacts immediately on both unplug and plug-in (including a full
     * battery at 0 mA), avoiding AverageCurrent's ~12 s lag keeping D+ high after unplug. */
    s_battery_power_present = data->current_ma >= USB_DISCHARGE_THRESHOLD_MA;
    if (s_battery_power_present) {
        s_discharge_streak = 0;
        s_discharge_confirmed = false;
        atomic_store(&s_ext_power_until_ms, now + USB_EXT_POWER_TTL_MS);
    } else if (!s_discharge_confirmed) {
        const unsigned required = in_standby ? USB_DISCHARGE_STANDBY_SAMPLES : USB_DISCHARGE_AWAKE_SAMPLES;
        if ((!in_standby || data->average_current_ma < USB_DISCHARGE_THRESHOLD_MA) &&
            ++s_discharge_streak >= required) {
            s_discharge_confirmed = true;
            atomic_store(&s_ext_power_until_ms, 0);
        }
    }
}

static void notify_telemetry_task(void)
{
    if (s_telemetry_task) {
        xTaskNotifyGive(s_telemetry_task);
    }
}

void arc_power_notify_usb_event(void)
{
    notify_telemetry_task();
}

void arc_power_request_overtake_usb_window(void)
{
    atomic_store(&s_overtake_usb_until_ms, arc_now_ms() + (int64_t)OVERTAKE_USB_DEFAULT_WINDOW_MS);
    atomic_store(&s_overtake_usb_reattach_req, true);
    notify_telemetry_task();
    arc_overtake_notify();
}

bool arc_power_is_usb_held(void)
{
    return atomic_load(&s_usb_hold_active);
}

bool arc_power_auto_sleep_inhibited(void)
{
    return arc_usb_ready() || (atomic_load(&s_ext_power_until_ms) > arc_now_ms());
}

int32_t arc_power_batt_age_s(void)
{
    int64_t sample_ms = atomic_load(&s_batt_sample_ms);
    if (sample_ms == 0) {
        return -1;
    }
    return (int32_t)((arc_now_ms() - sample_ms) / 1000LL);
}

void arc_power_request_standby(void)
{
    atomic_store(&s_wake_req, false);
    atomic_store(&s_wake_voice_req, false);
    atomic_store(&s_standby_req, true);
    notify_telemetry_task();
}

void arc_power_request_wake(bool start_voice)
{
    atomic_store(&s_standby_req, false);
    if (start_voice) {
        atomic_store(&s_wake_voice_req, true);
    }
    atomic_store(&s_wake_req, true);
    notify_telemetry_task();
}

static void exit_connected_standby_locked(bool start_voice)
{
    if (!arc_state_is_standby()) {
        if (start_voice) {
            arc_action_request_voice_start();
        }
        return;
    }
    power_set_awake_locks(true);
    (void)esp_wifi_set_ps(WIFI_PS_NONE);
    arc_state_set_standby(false);
    bool usb_was_held = atomic_load(&s_usb_hold_active);
    sync_usb_power_policy_locked(false);
    arc_network_wake_wifi_retry();
    /* Start Voice audio/WSS in parallel with ST77916's 120 ms SLPOUT delay. */
    if (start_voice) {
        arc_action_request_voice_start();
    }
    arc_ui_exit_standby();
    arc_ble_tick();
    ESP_LOGI(TAG, "Woke from Connected Standby (voice=%d usb_hold=%d)", (int)start_voice, (int)usb_was_held);
}

static void enter_connected_standby_locked(void)
{
    if (arc_state_is_standby()) {
        return;
    }
    arc_telemetry_t snap;
    arc_state_snapshot(&snap);
    if (snap.ota_active || arc_overtake_is_active(&snap)) {
        return;
    }
    arc_action_request_voice_pause();
    if (arc_voice_is_live(&snap)) {
        for (unsigned wait = 0; wait < 25U; ++wait) {
            vTaskDelay(pdMS_TO_TICKS(100));
            arc_state_snapshot(&snap);
            if (!arc_voice_is_live(&snap)) {
                break;
            }
            if (atomic_load(&s_wake_req)) {
                return;
            }
        }
        if (arc_voice_is_live(&snap)) {
            ESP_LOGW(TAG, "Standby aborted: voice did not pause cleanly");
            return;
        }
    }
    arc_ui_enter_standby();
    arc_state_set_standby(true);
    arc_voice_notify();
    arc_ble_tick();
    (void)esp_wifi_set_ps(WIFI_PS_MAX_MODEM);
    /* Take arc_usb_apb (if needed) before dropping the awake locks: no Light Sleep gap on USB. */
    sync_usb_power_policy_locked(true);
    power_set_awake_locks(false);
    arc_state_snapshot(&snap);
    ESP_LOGI(TAG, "Entered Connected Standby (batt=%umV %dmA %u%% usb_hold=%d)",
             (unsigned)snap.battery_mv, (int)snap.battery_ma, (unsigned)snap.battery_percent,
             (int)atomic_load(&s_usb_hold_active));
}

void arc_power_wake_sync(bool start_voice)
{
    atomic_store(&s_standby_req, false);
    if (!s_power_lock) {
        return;
    }
    xSemaphoreTake(s_power_lock, portMAX_DELAY);
    const bool was_standby = arc_state_is_standby();
    exit_connected_standby_locked(start_voice);
    xSemaphoreGive(s_power_lock);
    if (was_standby) notify_telemetry_task();
}

bool arc_network_wifi_is_connected(void)
{
    return atomic_load(&s_wifi_phase) == WIFI_PHASE_CONNECTED;
}

void arc_network_wake_wifi_retry(void)
{
    atomic_store(&s_fast_retry_requested, true);
    if (s_wifi_events) {
        xEventGroupSetBits(s_wifi_events, WIFI_RETRY_NOW_BIT);
    }
}

static void make_node_id(char node[ARC_NODE_LEN])
{
    uint8_t mac[6];
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_STA));
    snprintf(node, ARC_NODE_LEN, "overtake-%02x%02x%02x", mac[3], mac[4], mac[5]);
}

/* Pure UTC civil-date-to-epoch conversion (independent of TZ/localtime). */
static int64_t utc_calendar_to_epoch(const bsp_sensor_datetime_t *dt)
{
    int64_t y = (int64_t)dt->year - (dt->month <= 2 ? 1 : 0);
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    uint32_t yoe = (uint32_t)(y - era * 400);
    uint32_t m = dt->month;
    uint32_t doy = (153U * (m + (m > 2 ? (uint32_t)-3 : 9U)) + 2U) / 5U + dt->day - 1U;
    uint32_t doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
    int64_t days = era * 146097LL + (int64_t)doe - 719468LL;
    return days * 86400LL + (int64_t)dt->hour * 3600LL + (int64_t)dt->minute * 60LL + (int64_t)dt->second;
}

static bool seed_clock_from_rtc(void)
{
    if (bsp_rtc_init() != ESP_OK) {
        arc_state_set_time(ARC_TIME_NONE);
        return false;
    }
    s_rtc_ready = true;
    bsp_sensor_datetime_t dt = {0};
    if (bsp_rtc_get_datetime(&dt) != ESP_OK || dt.year < MIN_VALID_RTC_YEAR) {
        arc_state_set_time(ARC_TIME_NONE);
        return false;
    }
    int64_t epoch = utc_calendar_to_epoch(&dt);
    if (epoch > 0) {
        struct timeval tv = {.tv_sec = (time_t)epoch, .tv_usec = 0};
        settimeofday(&tv, NULL);
        arc_state_set_time(ARC_TIME_RTC);
        return true;
    }
    arc_state_set_time(ARC_TIME_NONE);
    return false;
}

static void save_clock_to_rtc(void)
{
    if (!s_rtc_ready) {
        return;
    }
    time_t now = 0;
    time(&now);
    struct tm utc = {0};
    gmtime_r(&now, &utc);
    if (utc.tm_year + 1900 < (int)MIN_VALID_RTC_YEAR) {
        return;
    }
    bsp_sensor_datetime_t dt = {
        .year = (uint16_t)(utc.tm_year + 1900),
        .month = (uint8_t)(utc.tm_mon + 1),
        .day = (uint8_t)utc.tm_mday,
        .hour = (uint8_t)utc.tm_hour,
        .minute = (uint8_t)utc.tm_min,
        .second = (uint8_t)utc.tm_sec,
        .weekday = (uint8_t)utc.tm_wday,
    };
    (void)bsp_rtc_set_datetime(&dt);
}

static bool clock_is_valid(void)
{
    time_t now = 0;
    time(&now);
    return (int64_t)now >= MIN_VALID_EPOCH_S;
}

/* Direct zero-delay UDP/123 SNTP query to Cloudflare anycast IP so neither DNS stalls
 * nor lwIP's random startup delay can stall WireGuard TAI64N bringup. */
static bool sync_time_udp_direct(const char *ip_str)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        return false;
    }
    struct timeval tv = {
        .tv_sec = (time_t)(SNTP_FAST_UDP_TIMEOUT_MS / 1000U),
        .tv_usec = (suseconds_t)((SNTP_FAST_UDP_TIMEOUT_MS % 1000U) * 1000U),
    };
    (void)setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in dst = {0};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(123);
    if (inet_pton(AF_INET, ip_str, &dst.sin_addr) != 1) {
        close(sock);
        return false;
    }

    uint8_t req[48] = {0};
    req[0] = 0x1BU; /* LI=0, VN=3, Mode=3 (client) */
    uint8_t resp[48];
    bool synced = false;

    for (unsigned attempt = 0; attempt < SNTP_FAST_UDP_TRIES; ++attempt) {
        if (sendto(sock, req, sizeof(req), 0, (const struct sockaddr *)&dst, sizeof(dst)) == (ssize_t)sizeof(req)) {
            ssize_t n = recvfrom(sock, resp, sizeof(resp), 0, NULL, NULL);
            if (n >= 48) {
                uint32_t tx_sec_be = 0;
                uint32_t tx_frac_be = 0;
                memcpy(&tx_sec_be, resp + 40, sizeof(tx_sec_be));
                memcpy(&tx_frac_be, resp + 44, sizeof(tx_frac_be));
                uint32_t ntp_sec = ntohl(tx_sec_be);
                if (ntp_sec > (uint32_t)NTP_EPOCH_OFFSET) {
                    int64_t epoch = (int64_t)((uint64_t)ntp_sec - NTP_EPOCH_OFFSET);
                    if (epoch >= MIN_VALID_EPOCH_S) {
                        uint32_t usec = (uint32_t)(((uint64_t)ntohl(tx_frac_be) * 1000000ULL) >> 32);
                        struct timeval now_tv = {.tv_sec = (time_t)epoch, .tv_usec = (suseconds_t)usec};
                        settimeofday(&now_tv, NULL);
                        save_clock_to_rtc();
                        arc_state_set_time(ARC_TIME_NTP);
                        synced = true;
                        break;
                    }
                }
            }
        }
    }
    close(sock);
    return synced;
}

static bool sync_time_sntp(uint32_t timeout_ms)
{
    if (sync_time_udp_direct("162.159.200.1") || sync_time_udp_direct("162.159.200.123")) {
        return true;
    }
    /* Fallback to hostname SNTP if Cloudflare anycast IP is unreachable. */
    esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG_MULTIPLE(
        2, ESP_SNTP_SERVER_LIST("time.cloudflare.com", "pool.ntp.org")
    );
    if (esp_netif_sntp_init(&config) != ESP_OK) {
        return false;
    }
    esp_err_t result = esp_netif_sntp_sync_wait(pdMS_TO_TICKS(timeout_ms));
    esp_netif_sntp_deinit();
    if (result == ESP_OK) {
        save_clock_to_rtc();
        arc_state_set_time(ARC_TIME_NTP);
        return true;
    }
    return false;
}

static void wifi_link_down(void)
{
    arc_voice_notify();
    arc_state_set_wifi(ARC_WIFI_CONNECTING, s_provisioning.wifi_ssid, "", -127, s_wifi_reconnects);
    arc_ble_set_wifi_connected(false);
    xEventGroupSetBits(s_wifi_events, WIFI_PHASE_CHANGED_BIT);
}

static void wifi_event_handler(void *context, esp_event_base_t base, int32_t id, void *data)
{
    (void)context;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        xEventGroupSetBits(s_wifi_events, WIFI_STA_STARTED_BIT);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        wifi_phase_t connecting = WIFI_PHASE_CONNECTING;
        (void)atomic_compare_exchange_strong(&s_wifi_phase, &connecting, WIFI_PHASE_ASSOCIATED_WAIT_IP);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *event = data;
        atomic_store(&s_wifi_phase, WIFI_PHASE_DISCONNECTED);
        if (event->rssi < 0 && event->rssi > -127) {
            ESP_LOGW(TAG, "Wi-Fi disconnected (reason=%u rssi=%d dBm)", event->reason, event->rssi);
        } else {
            ESP_LOGW(TAG, "Wi-Fi disconnected (reason=%u rssi=unavailable)", event->reason);
        }
        s_wifi_reconnects++;
        wifi_link_down();
        xEventGroupSetBits(s_wifi_events, WIFI_STA_DISCONNECTED_BIT);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        wifi_phase_t connected = WIFI_PHASE_CONNECTED;
        if (atomic_compare_exchange_strong(&s_wifi_phase, &connected, WIFI_PHASE_DISCONNECTING)) {
            ESP_LOGW(TAG, "Wi-Fi lost its IP address; reconnecting");
            wifi_link_down();
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        wifi_phase_t phase = WIFI_PHASE_ASSOCIATED_WAIT_IP;
        if (!atomic_compare_exchange_strong(&s_wifi_phase, &phase, WIFI_PHASE_CONNECTED) &&
            phase != WIFI_PHASE_CONNECTED) {
            return;
        }
        const ip_event_got_ip_t *event = (const ip_event_got_ip_t *)data;
        char ip_buf[16];
        snprintf(ip_buf, sizeof(ip_buf), IPSTR, IP2STR(&event->ip_info.ip));
        wifi_ap_record_t ap = {0};
        int8_t rssi = (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) ? ap.rssi : -127;
        arc_state_set_wifi(ARC_WIFI_CONNECTED, s_provisioning.wifi_ssid, ip_buf, rssi, s_wifi_reconnects);
        arc_ble_set_wifi_connected(true);
        xEventGroupSetBits(s_wifi_events, WIFI_PHASE_CHANGED_BIT);
    }
}

static void load_user_prefs(void)
{
    arc_prefs_t prefs;
    arc_prefs_get(&prefs);
    nvs_handle_t handle;
    if (nvs_open(PREFS_NVS_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) {
        return;
    }
    uint8_t u8 = 0;
    uint16_t u16 = 0;
    if (nvs_get_u8(handle, "vol", &u8) == ESP_OK) {
        prefs.volume = u8;
    }
    if (nvs_get_u8(handle, "bri", &u8) == ESP_OK) {
        prefs.brightness = u8;
    }
    if (nvs_get_u16(handle, "slp", &u16) == ESP_OK) {
        prefs.auto_sleep_sec = u16;
    }
    nvs_close(handle);
    arc_prefs_set(prefs.volume, prefs.brightness, prefs.auto_sleep_sec, false);
}

static void save_user_prefs(const arc_prefs_t *prefs)
{
    if (!prefs) {
        return;
    }
    nvs_handle_t handle;
    if (nvs_open(PREFS_NVS_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) {
        return;
    }
    (void)nvs_set_u8(handle, "vol", prefs->volume);
    (void)nvs_set_u8(handle, "bri", prefs->brightness);
    (void)nvs_set_u16(handle, "slp", prefs->auto_sleep_sec);
    (void)nvs_commit(handle);
    nvs_close(handle);
}

static void boot_button_short_cb(void *button_handle, void *usr_data)
{
    (void)button_handle;
    (void)usr_data;
    arc_telemetry_t snap;
    arc_state_snapshot(&snap);
    if (arc_state_is_standby()) {
        arc_power_request_wake(arc_voice_can_start(&snap));
        return;
    }
    arc_action_request_screen_wake();
    if (arc_voice_is_live(&snap)) {
        arc_voice_levels_t levels;
        arc_state_get_voice_levels(&levels);
        const bool direct_overtake = snap.voice_state == ARC_VOICE_DESKTOP && arc_overtake_is_active(&snap);
        if (direct_overtake || snap.voice_state == ARC_VOICE_SPEAKING || levels.spk_rms > 0) {
            /* In Direct Overtake Control, interrupt hands voice back to Jarvis with the PC still paired. */
            arc_action_request_voice_interrupt();
        } else {
            arc_action_voice_primary(&snap);
        }
    } else if (arc_voice_can_start(&snap)) {
        arc_action_request_voice_start();
    } else {
        arc_action_request_ui_page_toggle();
    }
}

static void boot_button_double_cb(void *button_handle, void *usr_data)
{
    (void)button_handle;
    (void)usr_data;
    if (arc_state_is_standby()) {
        /* Double press wakes to HUD only (without starting Voice). */
        arc_power_request_wake(false);
        return;
    }
    arc_action_request_screen_wake();
    arc_action_request_ui_page_toggle();
}

static void boot_button_long_cb(void *button_handle, void *usr_data)
{
    (void)button_handle;
    (void)usr_data;
    const bool in_standby = arc_state_is_standby();
    if (in_standby) {
        arc_power_request_wake(false);
    }
    arc_telemetry_t snap;
    arc_state_snapshot(&snap);
    if (arc_overtake_is_active(&snap)) {
        arc_action_request_screen_wake();
        arc_action_request_overtake_abort();
    } else if (!in_standby) {
        arc_power_request_standby();
    }
}

static void init_boot_button(void)
{
    button_config_t cfg = {
        .long_press_time = 1500,
        .short_press_time = 50,
    };
    button_gpio_config_t gpio_cfg = {
        .gpio_num = BSP_BUTTON_BOOT,
        .active_level = 0,
        .enable_power_save = true,
    };
    button_handle_t handle = NULL;
    if (iot_button_new_gpio_device(&cfg, &gpio_cfg, &handle) == ESP_OK && handle) {
        (void)iot_button_register_cb(handle, BUTTON_SINGLE_CLICK, NULL, boot_button_short_cb, NULL);
        (void)iot_button_register_cb(handle, BUTTON_DOUBLE_CLICK, NULL, boot_button_double_cb, NULL);
        (void)iot_button_register_cb(handle, BUTTON_LONG_PRESS_START, NULL, boot_button_long_cb, NULL);
    }
}

static void telemetry_task(void *argument)
{
    (void)argument;
    bool battery_init_ok = false;
    bool unplug_abort_sent = false;
    int64_t last_battery_poll_ms = -(int64_t)STANDBY_BATTERY_POLL_MS;

    for (;;) {
        if (s_power_lock) {
            if (atomic_exchange(&s_wake_req, false)) {
                bool want_voice = atomic_exchange(&s_wake_voice_req, false);
                xSemaphoreTake(s_power_lock, portMAX_DELAY);
                exit_connected_standby_locked(want_voice);
                xSemaphoreGive(s_power_lock);
            } else if (atomic_exchange(&s_standby_req, false)) {
                xSemaphoreTake(s_power_lock, portMAX_DELAY);
                enter_connected_standby_locked();
                xSemaphoreGive(s_power_lock);
            }
        }

        bool in_standby = arc_state_is_standby();
        arc_state_set_usb(arc_usb_ready());

        uint32_t uptime_s = (uint32_t)(esp_timer_get_time() / 1000000LL);
        uint32_t internal_kb = (uint32_t)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024U);
        uint32_t psram_kb = (uint32_t)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) / 1024U);
        arc_state_set_system(uptime_s, internal_kb, psram_kb);

        if (arc_network_wifi_is_connected()) {
            wifi_ap_record_t ap = {0};
            if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
                arc_state_set_rssi(ap.rssi);
            }
        }

        const uint32_t battery_period_ms = in_standby ? STANDBY_BATTERY_POLL_MS : AWAKE_BATTERY_POLL_MS;
        const int64_t poll_now_ms = arc_now_ms();
        bsp_battery_data_t battery = {0};
        bool have_sample = false;
        if (poll_now_ms - last_battery_poll_ms >= battery_period_ms) {
            last_battery_poll_ms = poll_now_ms;
            if (!battery_init_ok) {
                battery_init_ok = (bsp_battery_init() == ESP_OK);
            }
            if (battery_init_ok) {
                esp_err_t ret = bsp_battery_get_data(&battery);
                if (ret == ESP_OK) {
                    arc_state_set_battery(battery.present, battery.initialized, battery.percent,
                                          battery.voltage_mv, battery.current_ma, battery.temperature_c);
                    have_sample = true;
                } else if (ret == ESP_ERR_NOT_FINISHED) {
                    battery_init_ok = false;
                }
            }
        }

        if (s_power_lock) xSemaphoreTake(s_power_lock, portMAX_DELAY);
        in_standby = arc_state_is_standby();
        if (have_sample) record_battery_sample(&battery, in_standby);
        if (s_power_lock) sync_usb_power_policy_locked(in_standby);
        const bool usb_unplugged = !arc_usb_ready() && battery_discharge_confirmed();
        if (s_power_lock) xSemaphoreGive(s_power_lock);

        /* Without VBUS sense, a physical unplug mid-overtake shows up only as confirmed battery discharge
         * (overtake.c and usb_overtake.c deliberately tolerate a host suspend). Abort once per procedure. */
        if (!arc_state_is_overtake_active()) {
            unplug_abort_sent = false;
        } else if (!unplug_abort_sent && usb_unplugged) {
            unplug_abort_sent = true;
            ESP_LOGW(TAG, "USB unplugged (battery discharge confirmed); aborting overtake procedure");
            arc_action_request_overtake_abort();
        }

        arc_prefs_t dirty_prefs;
        if (arc_prefs_consume_dirty(&dirty_prefs)) {
            save_user_prefs(&dirty_prefs);
        }
        if (arc_action_consume_ble_pair()) {
            arc_ble_request_pair_window();
        }
        arc_ble_tick();

        const uint32_t next_battery_period = in_standby ? STANDBY_BATTERY_POLL_MS : AWAKE_BATTERY_POLL_MS;
        const int64_t until_poll = last_battery_poll_ms + next_battery_period - arc_now_ms();
        const uint32_t wait_ms = in_standby ? STANDBY_BATTERY_POLL_MS : TELEMETRY_POLL_MS;
        const uint32_t until_poll_ms = until_poll > 0 ? (uint32_t)until_poll : 1U;
        const TickType_t wait_ticks = pdMS_TO_TICKS(until_poll_ms < wait_ms ? until_poll_ms : wait_ms);
        (void)ulTaskNotifyTake(pdTRUE, wait_ticks ? wait_ticks : 1);
    }
}

static void start_wifi_station(void)
{
    xEventGroupClearBits(s_wifi_events, WIFI_STA_STARTED_BIT);
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    (void)xEventGroupWaitBits(s_wifi_events, WIFI_STA_STARTED_BIT, pdTRUE, pdFALSE, portMAX_DELAY);
}

static void finish_wifi_disconnect(void)
{
    if (atomic_load(&s_wifi_phase) != WIFI_PHASE_DISCONNECTING) {
        return;
    }

    xEventGroupClearBits(s_wifi_events, WIFI_STA_DISCONNECTED_BIT);
    esp_err_t result = esp_wifi_disconnect();
    if (result == ESP_OK && atomic_load(&s_wifi_phase) == WIFI_PHASE_DISCONNECTING) {
        (void)xEventGroupWaitBits(s_wifi_events, WIFI_STA_DISCONNECTED_BIT, pdTRUE, pdFALSE,
                                 pdMS_TO_TICKS(WIFI_DISCONNECT_TIMEOUT_MS));
    }
    if (atomic_load(&s_wifi_phase) == WIFI_PHASE_DISCONNECTING) {
        /* Cancelling a scan may produce no disconnect event. Stop the STA before any new connect. */
        ESP_LOGW(TAG, "Wi-Fi disconnect unconfirmed (%s); restarting station", esp_err_to_name(result));
        ESP_ERROR_CHECK(esp_wifi_stop());
        start_wifi_station();
        atomic_store(&s_wifi_phase, WIFI_PHASE_DISCONNECTED);
    }
}

static bool wait_for_wifi_ip(int64_t deadline_ms)
{
    for (;;) {
        wifi_phase_t phase = atomic_load(&s_wifi_phase);
        if (phase != WIFI_PHASE_CONNECTING && phase != WIFI_PHASE_ASSOCIATED_WAIT_IP) {
            return phase == WIFI_PHASE_CONNECTED;
        }
        int64_t remaining_ms = deadline_ms - arc_now_ms();
        if (remaining_ms <= 0) {
            bool waiting_for_ip = phase == WIFI_PHASE_ASSOCIATED_WAIT_IP;
            if (atomic_compare_exchange_strong(&s_wifi_phase, &phase, WIFI_PHASE_DISCONNECTING)) {
                ESP_LOGW(TAG, "Wi-Fi attempt timed out after %u ms (%s)", WIFI_ATTEMPT_TIMEOUT_MS,
                         waiting_for_ip ? "DHCP" : "scan/association");
                return false;
            }
        } else {
            (void)xEventGroupWaitBits(s_wifi_events, WIFI_PHASE_CHANGED_BIT, pdTRUE, pdFALSE,
                                     pdMS_TO_TICKS(remaining_ms));
        }
    }
}

static bool wait_for_wifi_retry(uint32_t retry_ms)
{
    int64_t deadline_ms = arc_now_ms() + retry_ms;
    while (!atomic_exchange(&s_fast_retry_requested, false)) {
        int64_t remaining_ms = deadline_ms - arc_now_ms();
        if (remaining_ms <= 0) {
            return false;
        }
        (void)xEventGroupWaitBits(s_wifi_events, WIFI_RETRY_NOW_BIT, pdTRUE, pdFALSE,
                                 pdMS_TO_TICKS(remaining_ms));
    }
    return true;
}

static void connect_wifi(bool reconnect)
{
    uint32_t backoff_ms = 0;
    uint32_t retry_ms = reconnect && arc_state_is_standby() ? WIFI_RETRY_BACKOFF_MIN_MS : 0;
    for (;;) {
        finish_wifi_disconnect();
        if (wait_for_wifi_retry(retry_ms)) {
            backoff_ms = 0;
        }
        atomic_store(&s_wifi_phase, WIFI_PHASE_CONNECTING);
        xEventGroupClearBits(s_wifi_events, WIFI_PHASE_CHANGED_BIT);
        int64_t deadline_ms = arc_now_ms() + WIFI_ATTEMPT_TIMEOUT_MS;
        esp_err_t result = esp_wifi_connect();
        if (result == ESP_OK) {
            ESP_LOGI(TAG, "esp_wifi_connect: %s (%#x)", esp_err_to_name(result), (unsigned)result);
            if (wait_for_wifi_ip(deadline_ms)) {
                return;
            }
        } else {
            ESP_LOGW(TAG, "esp_wifi_connect: %s (%#x)", esp_err_to_name(result), (unsigned)result);
            wifi_phase_t connecting = WIFI_PHASE_CONNECTING;
            wifi_phase_t next = result == ESP_ERR_WIFI_STATE ? WIFI_PHASE_DISCONNECTING : WIFI_PHASE_DISCONNECTED;
            (void)atomic_compare_exchange_strong(&s_wifi_phase, &connecting, next);
        }

        if (backoff_ms == 0) {
            backoff_ms = WIFI_RETRY_BACKOFF_MIN_MS;
        } else if (backoff_ms < WIFI_RETRY_BACKOFF_MAX_MS) {
            backoff_ms += WIFI_RETRY_BACKOFF_STEP_MS;
        }
        retry_ms = arc_state_is_standby() && backoff_ms >= WIFI_RETRY_BACKOFF_MAX_MS
                       ? WIFI_RETRY_STANDBY_MS : backoff_ms;
    }
}

static void network_task(void *argument)
{
    (void)argument;
    (void)seed_clock_from_rtc();
    bool ntp_synced = false;
    bool overtake_started = false;
    bool ota_confirmed = false;
    uint32_t sntp_attempts = 0;

    esp_netif_t *netif = esp_netif_create_default_wifi_sta();
    if (!netif) {
        arc_state_set_wifi(ARC_WIFI_FAILED, s_provisioning.wifi_ssid, "", -127, 0);
        vTaskDelete(NULL);
        return;
    }

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, wifi_event_handler, NULL));

    wifi_config_t config = {
        .sta = {
            .listen_interval = 10,
            .threshold.authmode = WIFI_AUTH_WPA2_PSK,
            .sae_pwe_h2e = WPA3_SAE_PWE_BOTH,
            .pmf_cfg = {.capable = true, .required = false},
        },
    };
    strlcpy((char *)config.sta.ssid, s_provisioning.wifi_ssid, sizeof(config.sta.ssid));
    strlcpy((char *)config.sta.password, s_provisioning.wifi_pass, sizeof(config.sta.password));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &config));
    explicit_bzero(&config, sizeof(config));
    start_wifi_station();
    connect_wifi(false);

    for (;;) {
        if (!arc_network_wifi_is_connected()) {
            arc_ota_stop();
            arc_tunnel_disconnect();
            (void)esp_wifi_set_ps(WIFI_PS_NONE);
            connect_wifi(true);
        }

        /* Fast SNTP before WireGuard so TAI64N stays strictly monotonic across power cycles
         * (especially without a battery, where the RTC resets to 2000 and the hub drops 1970 handshakes). */
        if (!ntp_synced) {
            if (sync_time_sntp(SNTP_FALLBACK_TIMEOUT_MS)) {
                ntp_synced = true;
                sntp_attempts = 0;
            } else if (!clock_is_valid() && sntp_attempts < SNTP_MAX_PRE_WG_ATTEMPTS) {
                sntp_attempts++;
                vTaskDelay(pdMS_TO_TICKS(SNTP_RETRY_DELAY_MS));
                continue;
            } else {
                sntp_attempts = 0;
            }
        }

        if (!arc_tunnel_is_up()) {
            xEventGroupClearBits(s_wifi_events, WIFI_PHASE_CHANGED_BIT);
            if (arc_tunnel_connect(&s_provisioning) != ESP_OK) {
                uint32_t retry_ms = arc_state_is_standby() ? WG_RETRY_STANDBY_MS : WG_RETRY_AWAKE_MS;
                if (arc_network_wifi_is_connected()) {
                    (void)xEventGroupWaitBits(s_wifi_events, WIFI_PHASE_CHANGED_BIT, pdTRUE, pdFALSE,
                                             pdMS_TO_TICKS(retry_ms));
                }
                continue;
            }
        }

        /* Confirm a freshly flashed image only once it can be reached for another OTA over WireGuard. */
        esp_err_t ota_err = arc_ota_start(&s_provisioning);
        if (ota_err == ESP_OK) {
            if (!ota_confirmed) {
                arc_ota_confirm_running_app();
                ota_confirmed = true;
            }
        } else {
            ESP_LOGW(TAG, "OTA server unavailable: %s", esp_err_to_name(ota_err));
        }

        if (!overtake_started) {
            if (arc_overtake_start(s_node, &s_provisioning) == ESP_OK) {
                overtake_started = true;
            }
        }

        /* Re-apply modem sleep if we reconnected while in Connected Standby. */
        if (arc_state_is_standby()) {
            (void)esp_wifi_set_ps(WIFI_PS_MAX_MODEM);
        }

        /* Monitor the link while connected, blocking on disconnect to avoid frequent light-sleep wakeups.
         * While awake, poll WireGuard so the HUD's WG state stays accurate; skip it in standby so tcpip
         * stays asleep. WIFI_RETRY_NOW_BIT (wake / BLE connect) is consumed here to refresh WG at once. */
        while (arc_network_wifi_is_connected()) {
            uint32_t monitor_ms = arc_state_is_standby() ? WIFI_MONITOR_STANDBY_MS : WIFI_MONITOR_AWAKE_MS;
            (void)xEventGroupWaitBits(s_wifi_events, WIFI_PHASE_CHANGED_BIT | WIFI_RETRY_NOW_BIT,
                                     pdTRUE, pdFALSE, pdMS_TO_TICKS(monitor_ms));
            if (arc_network_wifi_is_connected() && !arc_state_is_standby()) {
                arc_tunnel_poll_state();
            }
        }
    }
}

static void start_telemetry_task(void)
{
    xTaskCreate(telemetry_task, "arc_telemetry", TELEMETRY_TASK_STACK, NULL, TELEMETRY_TASK_PRIORITY,
                &s_telemetry_task);
}

static void halt_with_boot_error(const char *stage, const char *identity_err, const char *overtake_err)
{
    arc_state_set_identity(s_node, false, identity_err);
    arc_state_set_overtake(ARC_OVERTAKE_ERROR, stage, "", overtake_err, 0);
    start_telemetry_task();
}

void app_main(void)
{
    arc_ota_log_init();
    ESP_LOGI(TAG, "Jarvis Arc %s", ARC_FW_VERSION);
    arc_state_init();
    arc_crash_capture_boot_reason();
    init_power_management();
    make_node_id(s_node);

    /* Hold LCD backlight off until LVGL has rendered the initial frame. */
    (void)bsp_display_brightness_init();
    /* Never erase NVS automatically: it holds the provisioning secrets. Show the error and wait for
     * provision.py to rewrite the partition instead. */
    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err != ESP_OK) {
        ESP_LOGE(TAG, "NVS init failed: %s", esp_err_to_name(nvs_err));
        if (arc_ui_start() != ESP_OK) {
            ESP_LOGW(TAG, "Display init failed; continuing headless");
        }
        init_boot_button();
        halt_with_boot_error("nvs_error", NVS_ERROR_TEXT, NVS_ERROR_TEXT);
        return;
    }
    load_user_prefs();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    /* Bring up the round 360x360 telemetry screen right away so boot state is visible. */
    if (arc_ui_start() != ESP_OK) {
        ESP_LOGW(TAG, "Display init failed; continuing headless");
    }

    /* Match Waveshare bsp_init() order: initialize audio codecs before Wi-Fi/sensors start. */
    if (bsp_extra_codec_init() != ESP_OK) {
        ESP_LOGW(TAG, "Early audio codec init failed; will retry on voice connect");
    } else {
        arc_prefs_t prefs;
        arc_prefs_get(&prefs);
        (void)bsp_extra_codec_volume_set(prefs.volume, NULL);
    }

    init_boot_button();

    esp_err_t prov_err = arc_provisioning_load(&s_provisioning);
    if (prov_err != ESP_OK) {
        halt_with_boot_error("unprovisioned", "Not provisioned (run provision.py)", "Run tools/provision.py");
        return;
    }

    arc_state_set_identity(s_node, true, NULL);
    arc_state_set_voice_config(s_provisioning.voice_configured);
    arc_state_set_wifi(ARC_WIFI_CONNECTING, s_provisioning.wifi_ssid, "", -127, 0);

    /* Enumerate USB composite HID + CDC immediately while Wi-Fi and WireGuard come up. */
    ESP_ERROR_CHECK(arc_usb_start());

    /* Start voice worker (stays disconnected until user presses BOOT or taps Voice). */
    if (s_provisioning.voice_configured) {
        (void)arc_voice_start(&s_provisioning);
    }

    s_wifi_events = xEventGroupCreate();
    ESP_ERROR_CHECK(s_wifi_events ? ESP_OK : ESP_ERR_NO_MEM);

    /* Start BLE HID wake-beacon (only advertises while Wi-Fi is down or BT PAIR is tapped). */
    if (arc_ble_start() != ESP_OK) {
        ESP_LOGW(TAG, "BLE wake-beacon init failed; continuing Wi-Fi only");
    }

    start_telemetry_task();
    xTaskCreate(network_task, "arc_network", 6144, NULL, 5, NULL);
    arc_crash_mark("idle");
}
