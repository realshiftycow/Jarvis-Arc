#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    ARC_WIFI_OFF = 0,
    ARC_WIFI_CONNECTING,
    ARC_WIFI_CONNECTED,
    ARC_WIFI_FAILED,
} arc_wifi_state_t;

typedef enum {
    ARC_TIME_NONE = 0,
    ARC_TIME_RTC,
    ARC_TIME_NTP,
} arc_time_source_t;

typedef enum {
    ARC_WG_DOWN = 0,
    ARC_WG_HANDSHAKING,
    ARC_WG_UP,
    ARC_WG_FAILED,
} arc_wg_state_t;

typedef enum {
    ARC_OVERTAKE_IDLE = 0,
    ARC_OVERTAKE_CONNECTING,
    ARC_OVERTAKE_WAITING,
    ARC_OVERTAKE_LAUNCHING,
    ARC_OVERTAKE_PAIRED,
    ARC_OVERTAKE_ERROR,
} arc_overtake_state_t;

typedef enum {
    ARC_TOOL_NONE = 0,
    ARC_TOOL_SCREENSHOT,
    ARC_TOOL_POWERSHELL,
    ARC_TOOL_CLICK,
    ARC_TOOL_TYPE,
    ARC_TOOL_SHORTCUT,
    ARC_TOOL_SCROLL,
    ARC_TOOL_LAUNCH,
    ARC_TOOL_ACT,
    ARC_TOOL_QUERY,
    ARC_TOOL_OTHER,
} arc_overtake_tool_kind_t;

typedef enum {
    ARC_AGENT_IDLE = 0,
    ARC_AGENT_THINKING,
    ARC_AGENT_RUNNING,
    ARC_AGENT_RETRYING,
    ARC_AGENT_COMPLETED,
    ARC_AGENT_FAILED,
    ARC_AGENT_CANCELLED,
} arc_overtake_agent_status_t;

#define ARC_OVERTAKE_TARGET_CENTER 0.5f
typedef struct {
    float x;
    float y;
    int8_t scroll_dir;
    uint8_t key_count;
} arc_overtake_motion_t;

typedef enum {
    ARC_VOICE_OFF = 0,
    ARC_VOICE_CONNECTING,
    ARC_VOICE_READY,
    ARC_VOICE_IDLE,
    ARC_VOICE_STARTING,
    ARC_VOICE_LISTENING,
    ARC_VOICE_SPEAKING,
    ARC_VOICE_SLEEPING,
    ARC_VOICE_WAKING,
    ARC_VOICE_RECONNECTING,
    ARC_VOICE_SWITCHING,
    ARC_VOICE_DESKTOP,
    ARC_VOICE_ERROR,
} arc_voice_state_t;

typedef enum {
    ARC_VOICE_TURN_IDLE = 0,
    ARC_VOICE_TURN_HEARING,
    ARC_VOICE_TURN_PROCESSING,
} arc_voice_turn_t;

typedef enum {
    ARC_BLE_OFF = 0,
    ARC_BLE_WAKING,
    ARC_BLE_PAIRING,
    ARC_BLE_CONNECTED,
} arc_ble_state_t;

typedef struct {
    uint16_t spk_rms;
    uint16_t spk_bass;
    uint16_t spk_mid;
    uint16_t spk_high;
    uint16_t mic_rms;
    uint16_t mic_bass;
    uint16_t mic_mid;
    uint16_t mic_high;
    uint32_t spk_seq;
    uint32_t mic_seq;
} arc_voice_levels_t;

typedef struct {
    char node[16];
    bool provisioned;
    char boot_error[80];

    arc_wifi_state_t wifi_state;
    char wifi_ssid[33];
    char wifi_ip[16];
    int8_t wifi_rssi;
    uint32_t wifi_reconnects;

    arc_time_source_t time_source;

    arc_wg_state_t wg_state;
    char wg_ip[16];
    char wg_endpoint[48];

    bool usb_mounted;

    arc_overtake_state_t overtake_state;
    char overtake_stage[32];
    char overtake_pc_label[65];
    char overtake_last_error[96];
    uint8_t overtake_attempt;
    uint32_t overtake_calls;
    bool overtake_call_in_flight;
    int64_t overtake_call_finished_ms;
    arc_overtake_tool_kind_t overtake_tool_kind;
    float overtake_target_x;
    float overtake_target_y;
    uint32_t overtake_call_seq;
    int8_t overtake_scroll_dir;
    uint8_t overtake_key_count;
    char overtake_tool_label[20];
    char overtake_tool_arg[64];
    uint32_t overtake_last_rx_bytes;
    uint32_t overtake_last_rtt_ms;
    bool overtake_last_ok;
    arc_overtake_agent_status_t overtake_agent_status;
    uint16_t overtake_agent_step;
    uint16_t overtake_agent_max_steps;
    char overtake_agent_action[48];
    char overtake_agent_note[120];
    int64_t overtake_completed_at_ms;
    uint32_t overtake_completion_seq;
    bool overtake_completion_pending;

    arc_voice_state_t voice_state;
    arc_voice_turn_t voice_turn;
    bool voice_configured;
    bool voice_connected;
    bool voice_paused;
    bool voice_muted;
    bool voice_aec_active;
    uint32_t voice_tx_frames;
    uint32_t voice_rx_frames;
    char voice_personality[32];
    char voice_detail[64];

    arc_ble_state_t ble_state;
    uint8_t ble_bonds;

    bool ota_active;
    uint8_t ota_percent;
    char ota_detail[48];

    bool battery_present;
    bool battery_ready;
    uint16_t battery_percent;
    uint16_t battery_mv;
    int16_t battery_ma;
    float battery_temp_c;

    uint32_t uptime_s;
    uint32_t free_internal_kb;
    uint32_t free_psram_kb;
} arc_telemetry_t;

void arc_state_init(void);
void arc_state_snapshot(arc_telemetry_t *out);

void arc_state_set_identity(const char *node, bool provisioned, const char *boot_error);
void arc_state_set_wifi(arc_wifi_state_t state, const char *ssid, const char *ip, int8_t rssi, uint32_t reconnects);
void arc_state_set_rssi(int8_t rssi);
void arc_state_set_time(arc_time_source_t source);
void arc_state_set_wg(arc_wg_state_t state, const char *wg_ip, const char *endpoint);
void arc_state_set_usb(bool mounted);
void arc_state_set_overtake(
    arc_overtake_state_t state,
    const char *stage,
    const char *pc_label,
    const char *last_error,
    uint8_t attempt
);
void arc_state_overtake_call_begin(arc_overtake_tool_kind_t kind, const char *label, const char *arg,
                                   arc_overtake_motion_t motion);
void arc_state_overtake_call_end(bool ok, uint32_t rx_bytes, uint32_t rtt_ms);
void arc_state_overtake_call_pulse(arc_overtake_tool_kind_t kind, const char *label, const char *arg,
                                   arc_overtake_motion_t motion, bool ok, uint32_t rx_bytes, uint32_t rtt_ms);
void arc_state_set_overtake_progress(arc_overtake_agent_status_t status, uint16_t step,
                                     uint16_t max_steps, const char *action, const char *note);
void arc_state_reset_overtake_progress(void);
bool arc_overtake_completion_is_fresh(const arc_telemetry_t *s, int64_t now_ms);
void arc_state_mark_overtake_completion_shown(uint32_t seq);
void arc_state_set_voice_config(bool configured);
void arc_state_set_voice(arc_voice_state_t state, bool connected, bool muted,
                         const char *personality, const char *detail);
arc_voice_turn_t arc_state_set_voice_status(arc_voice_state_t state, arc_voice_turn_t turn, bool connected, bool muted,
                                             const char *personality, const char *detail);
void arc_state_clear_voice_turn(void);
void arc_state_set_voice_muted(bool muted);
void arc_state_set_voice_paused(bool paused);
void arc_state_set_voice_aec(bool active);
void arc_state_record_voice_tx(void);
void arc_state_record_voice_rx(void);
void arc_state_reset_voice_counters(void);

/* Fast lock-free audio animation levels (updated at 25 Hz, read at 30 Hz by LVGL). */
void arc_state_set_spk_levels(uint16_t rms, uint16_t bass, uint16_t mid, uint16_t high);
void arc_state_set_mic_levels(uint16_t rms, uint16_t bass, uint16_t mid, uint16_t high);
void arc_state_get_voice_levels(arc_voice_levels_t *out);

void arc_state_set_battery(bool present, bool ready, uint16_t percent, uint16_t mv, int16_t ma, float temp_c);
void arc_state_set_ble(arc_ble_state_t state, uint8_t bonds);
void arc_state_set_ota(bool active, uint8_t percent, const char *detail);
void arc_state_set_system(uint32_t uptime_s, uint32_t free_internal_kb, uint32_t free_psram_kb);

/* Control signals between UI/BOOT button and background workers. */
void arc_action_request_overtake_abort(void);
bool arc_action_overtake_abort_pending(void);
bool arc_action_consume_overtake_abort(void);

void arc_action_request_overtake_retry(void);
bool arc_action_consume_overtake_retry(void);

void arc_action_request_ui_page_toggle(void);
bool arc_action_consume_ui_page_toggle(void);

/* Voice lifecycle commands are latest-wins: a later request replaces an unconsumed earlier one. */
typedef enum {
    ARC_VOICE_CMD_NONE = 0,
    ARC_VOICE_CMD_START,
    ARC_VOICE_CMD_STOP,
    ARC_VOICE_CMD_PAUSE,
} arc_voice_cmd_t;

void arc_action_request_voice_start(void);
void arc_action_request_voice_stop(void);
void arc_action_request_voice_pause(void);
arc_voice_cmd_t arc_action_consume_voice_cmd(void);

void arc_action_request_voice_mute_toggle(void);
bool arc_action_consume_voice_mute_toggle(void);

void arc_action_request_voice_start_listening(void);
bool arc_action_consume_voice_start_listening(void);

void arc_action_request_voice_interrupt(void);
bool arc_action_consume_voice_interrupt(void);

static inline bool arc_voice_is_live(const arc_telemetry_t *s)
{
    return s && !s->voice_paused && (s->voice_connected || s->voice_state == ARC_VOICE_CONNECTING);
}

static inline bool arc_voice_is_speaking(const arc_telemetry_t *s)
{
    return arc_voice_is_live(s) && s->voice_state == ARC_VOICE_SPEAKING && !s->voice_muted;
}

static inline bool arc_voice_is_busy(const arc_telemetry_t *s)
{
    return arc_voice_is_live(s) && s->voice_state != ARC_VOICE_ERROR;
}

static inline bool arc_voice_can_start(const arc_telemetry_t *s)
{
    return s && s->voice_configured;
}

static inline bool arc_overtake_is_active_state(arc_overtake_state_t st)
{
    return st == ARC_OVERTAKE_WAITING || st == ARC_OVERTAKE_LAUNCHING || st == ARC_OVERTAKE_PAIRED;
}

static inline bool arc_overtake_is_active(const arc_telemetry_t *s)
{
    return s && arc_overtake_is_active_state(s->overtake_state);
}

/* Single-field queries for hot loops that must not copy the whole telemetry snapshot. */
bool arc_state_is_overtake_active(void);
bool arc_state_is_voice_live(void);

typedef struct {
    uint8_t volume;          /* Speaker volume 0..100 (default 80) */
    uint8_t brightness;      /* Active backlight 10..100 (default 85) */
    uint16_t auto_sleep_sec; /* 0 = off, else seconds of inactivity before screen sleep */
} arc_prefs_t;

void arc_prefs_get(arc_prefs_t *out);
void arc_prefs_set(uint8_t volume, uint8_t brightness, uint16_t auto_sleep_sec, bool mark_dirty);
bool arc_prefs_consume_dirty(arc_prefs_t *out);

void arc_state_set_standby(bool standby);
bool arc_state_is_standby(void);

void arc_action_request_screen_wake(void);
bool arc_action_consume_screen_wake(void);

void arc_action_request_ble_pair(void);
bool arc_action_consume_ble_pair(void);

void arc_action_voice_primary(const arc_telemetry_t *s);
void arc_state_clear_voice_error(void);
void arc_crash_mark(const char *stage);
void arc_crash_capture_boot_reason(void);

#ifdef __cplusplus
}
#endif
