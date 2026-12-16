#include "arc_state.h"
#include "arc.h"
#include "arc_util.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "esp_attr.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define CRASH_CRUMB_MAGIC 0xA2C57A6EU
#define DEFAULT_PREF_VOLUME 80U
#define DEFAULT_PREF_BRIGHTNESS 85U
#define MIN_PREF_BRIGHTNESS 10U
#define DEFAULT_PREF_AUTO_SLEEP_SEC 60U
#define COMPLETE_VISIBLE_MS 5000

typedef struct {
    uint32_t magic;
    char stage[32];
} arc_crash_crumb_t;

static RTC_NOINIT_ATTR arc_crash_crumb_t s_crash_crumb;

static SemaphoreHandle_t s_lock;
static arc_telemetry_t s_state;
static arc_overtake_agent_status_t s_gateway_agent_status;
static bool s_completion_shown;

/* One-shot UI/BOOT requests, one bit each; consumed with an atomic fetch-and-clear. */
#define ACTION_OVERTAKE_ABORT ((uint_fast32_t)1U << 0)
#define ACTION_OVERTAKE_RETRY ((uint_fast32_t)1U << 1)
#define ACTION_UI_PAGE_TOGGLE ((uint_fast32_t)1U << 2)
#define ACTION_VOICE_MUTE_TOGGLE ((uint_fast32_t)1U << 3)
#define ACTION_VOICE_START_LISTENING ((uint_fast32_t)1U << 4)
#define ACTION_SCREEN_WAKE ((uint_fast32_t)1U << 5)
#define ACTION_BLE_PAIR ((uint_fast32_t)1U << 6)
#define ACTION_VOICE_INTERRUPT ((uint_fast32_t)1U << 7)

static atomic_uint_fast32_t s_actions;
static atomic_int s_voice_cmd; /* arc_voice_cmd_t, latest request wins */
static atomic_bool s_standby;
static atomic_bool s_prefs_dirty;
static arc_prefs_t s_prefs;

static atomic_uint_fast32_t s_spk_rms;
static atomic_uint_fast32_t s_spk_bass;
static atomic_uint_fast32_t s_spk_mid;
static atomic_uint_fast32_t s_spk_high;
static atomic_uint_fast32_t s_spk_seq;
static atomic_uint_fast32_t s_mic_rms;
static atomic_uint_fast32_t s_mic_bass;
static atomic_uint_fast32_t s_mic_mid;
static atomic_uint_fast32_t s_mic_high;
static atomic_uint_fast32_t s_mic_seq;

static void copy_str(char *dst, size_t size, const char *src)
{
    if (!dst || size == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    strlcpy(dst, src, size);
}

void arc_state_init(void)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
    }
    memset(&s_state, 0, sizeof(s_state));
    s_gateway_agent_status = ARC_AGENT_IDLE;
    s_completion_shown = false;
    s_state.wifi_rssi = -127;
    s_state.overtake_target_x = s_state.overtake_target_y = ARC_OVERTAKE_TARGET_CENTER;
    s_state.overtake_key_count = 2;
    copy_str(s_state.node, sizeof(s_state.node), "overtake-000000");
    copy_str(s_state.overtake_stage, sizeof(s_state.overtake_stage), "boot");
    copy_str(s_state.voice_personality, sizeof(s_state.voice_personality), "Jarvis");
    copy_str(s_state.voice_detail, sizeof(s_state.voice_detail), "Tap Voice or BOOT");
    s_prefs.volume = DEFAULT_PREF_VOLUME;
    s_prefs.brightness = DEFAULT_PREF_BRIGHTNESS;
    s_prefs.auto_sleep_sec = DEFAULT_PREF_AUTO_SLEEP_SEC;
}

void arc_state_snapshot(arc_telemetry_t *out)
{
    if (!out) {
        return;
    }
    if (!s_lock) {
        memset(out, 0, sizeof(*out));
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_state;
    xSemaphoreGive(s_lock);
}

void arc_state_set_identity(const char *node, bool provisioned, const char *boot_error)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (node) {
        copy_str(s_state.node, sizeof(s_state.node), node);
    }
    s_state.provisioned = provisioned;
    if (boot_error) {
        copy_str(s_state.boot_error, sizeof(s_state.boot_error), boot_error);
    }
    xSemaphoreGive(s_lock);
}

void arc_state_set_wifi(arc_wifi_state_t state, const char *ssid, const char *ip, int8_t rssi, uint32_t reconnects)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.wifi_state = state;
    if (ssid) {
        copy_str(s_state.wifi_ssid, sizeof(s_state.wifi_ssid), ssid);
    }
    if (ip) {
        copy_str(s_state.wifi_ip, sizeof(s_state.wifi_ip), ip);
    }
    s_state.wifi_rssi = rssi;
    s_state.wifi_reconnects = reconnects;
    xSemaphoreGive(s_lock);
}

void arc_state_set_rssi(int8_t rssi)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.wifi_rssi = rssi;
    xSemaphoreGive(s_lock);
}

void arc_state_set_time(arc_time_source_t source)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.time_source = source;
    xSemaphoreGive(s_lock);
}

void arc_state_set_wg(arc_wg_state_t state, const char *wg_ip, const char *endpoint)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.wg_state = state;
    if (wg_ip) {
        copy_str(s_state.wg_ip, sizeof(s_state.wg_ip), wg_ip);
    }
    if (endpoint) {
        copy_str(s_state.wg_endpoint, sizeof(s_state.wg_endpoint), endpoint);
    }
    xSemaphoreGive(s_lock);
}

void arc_state_set_usb(bool mounted)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.usb_mounted = mounted;
    xSemaphoreGive(s_lock);
}

static void reset_overtake_progress_locked(void)
{
    s_state.overtake_agent_status = ARC_AGENT_IDLE;
    s_state.overtake_agent_step = 0;
    s_state.overtake_agent_max_steps = 0;
    s_state.overtake_agent_action[0] = '\0';
    s_state.overtake_agent_note[0] = '\0';
    s_state.overtake_completion_pending = false;
    s_completion_shown = false;
}

void arc_state_reset_overtake_progress(void)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    reset_overtake_progress_locked();
    xSemaphoreGive(s_lock);
}

void arc_state_set_overtake(
    arc_overtake_state_t state,
    const char *stage,
    const char *pc_label,
    const char *last_error,
    uint8_t attempt
)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    arc_overtake_state_t previous = s_state.overtake_state;
    bool launching = state == ARC_OVERTAKE_LAUNCHING && previous != ARC_OVERTAKE_LAUNCHING;
    if (launching) {
        s_state.overtake_calls = 0;
    }
    if (launching ||
        (state == ARC_OVERTAKE_IDLE && arc_overtake_is_active_state(previous))) {
        s_state.overtake_call_in_flight = false;
        s_state.overtake_call_finished_ms = 0;
        s_state.overtake_tool_kind = ARC_TOOL_NONE;
        s_state.overtake_target_x = s_state.overtake_target_y = ARC_OVERTAKE_TARGET_CENTER;
        s_state.overtake_scroll_dir = 0;
        s_state.overtake_key_count = 2;
        s_state.overtake_tool_label[0] = '\0';
        s_state.overtake_tool_arg[0] = '\0';
        s_state.overtake_last_rx_bytes = 0;
        s_state.overtake_last_rtt_ms = 0;
        s_state.overtake_last_ok = false;
        reset_overtake_progress_locked();
    }
    s_state.overtake_state = state;
    if (stage) {
        copy_str(s_state.overtake_stage, sizeof(s_state.overtake_stage), stage);
    }
    if (pc_label) {
        copy_str(s_state.overtake_pc_label, sizeof(s_state.overtake_pc_label), pc_label);
    }
    if (last_error) {
        copy_str(s_state.overtake_last_error, sizeof(s_state.overtake_last_error), last_error);
    }
    s_state.overtake_attempt = attempt;
    xSemaphoreGive(s_lock);
}

static void set_overtake_call_locked(arc_overtake_tool_kind_t kind, const char *label, const char *arg,
                                    arc_overtake_motion_t motion)
{
    s_state.overtake_tool_kind = kind;
    s_state.overtake_target_x = motion.x;
    s_state.overtake_target_y = motion.y;
    s_state.overtake_scroll_dir = motion.scroll_dir;
    s_state.overtake_key_count = motion.key_count;
    ++s_state.overtake_call_seq;
    copy_str(s_state.overtake_tool_label, sizeof(s_state.overtake_tool_label), label);
    copy_str(s_state.overtake_tool_arg, sizeof(s_state.overtake_tool_arg), arg);
}

static void finish_overtake_call_locked(bool ok, uint32_t rx_bytes, uint32_t rtt_ms)
{
    if (ok) {
        s_state.overtake_calls++;
    }
    s_state.overtake_call_in_flight = false;
    s_state.overtake_call_finished_ms = arc_now_ms();
    s_state.overtake_last_ok = ok;
    s_state.overtake_last_rx_bytes = rx_bytes;
    s_state.overtake_last_rtt_ms = rtt_ms;
}

void arc_state_overtake_call_begin(arc_overtake_tool_kind_t kind, const char *label, const char *arg,
                                   arc_overtake_motion_t motion)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.overtake_call_in_flight = true;
    set_overtake_call_locked(kind, label, arg, motion);
    xSemaphoreGive(s_lock);
}

void arc_state_overtake_call_end(bool ok, uint32_t rx_bytes, uint32_t rtt_ms)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_state.overtake_call_in_flight) {
        finish_overtake_call_locked(ok, rx_bytes, rtt_ms);
    }
    xSemaphoreGive(s_lock);
}

void arc_state_overtake_call_pulse(arc_overtake_tool_kind_t kind, const char *label, const char *arg,
                                   arc_overtake_motion_t motion, bool ok, uint32_t rx_bytes, uint32_t rtt_ms)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_state.overtake_call_in_flight) {
        set_overtake_call_locked(kind, label, arg, motion);
        finish_overtake_call_locked(ok, rx_bytes, rtt_ms);
    }
    xSemaphoreGive(s_lock);
}

static bool is_call_note(const char *note)
{
    return !note || !*note || strncasecmp(note, "calling ", sizeof("calling ") - 1) == 0;
}

static bool voice_dismisses_completion_locked(void)
{
    return s_state.voice_turn != ARC_VOICE_TURN_IDLE ||
           (s_completion_shown && arc_voice_is_speaking(&s_state));
}

bool arc_overtake_completion_is_fresh(const arc_telemetry_t *s, int64_t now_ms)
{
    return s->overtake_agent_status == ARC_AGENT_COMPLETED && s->overtake_completion_pending &&
           now_ms - s->overtake_completed_at_ms < COMPLETE_VISIBLE_MS;
}

void arc_state_mark_overtake_completion_shown(uint32_t seq)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (seq == s_state.overtake_completion_seq && arc_overtake_completion_is_fresh(&s_state, arc_now_ms())) {
        s_completion_shown = true;
        if (voice_dismisses_completion_locked()) {
            s_state.overtake_completion_pending = false;
        }
    }
    xSemaphoreGive(s_lock);
}

void arc_state_set_overtake_progress(arc_overtake_agent_status_t status, uint16_t step,
                                     uint16_t max_steps, const char *action, const char *note)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    /* A local reset can clear the UI while the voice server still holds its last wire status. */
    const bool new_completion = status == ARC_AGENT_COMPLETED && s_gateway_agent_status != ARC_AGENT_COMPLETED;
    s_gateway_agent_status = status;
    if (arc_overtake_is_active_state(s_state.overtake_state)) {
        if (new_completion) {
            s_state.overtake_completed_at_ms = arc_now_ms();
            ++s_state.overtake_completion_seq;
            s_completion_shown = false;
            s_state.overtake_completion_pending = !voice_dismisses_completion_locked();
        } else if (status != ARC_AGENT_COMPLETED) {
            s_state.overtake_completion_pending = false;
        }
        bool preserve_note = status == ARC_AGENT_RUNNING && step == s_state.overtake_agent_step &&
                             is_call_note(note) && !is_call_note(s_state.overtake_agent_note);
        s_state.overtake_agent_status = status;
        s_state.overtake_agent_step = step;
        s_state.overtake_agent_max_steps = max_steps;
        copy_str(s_state.overtake_agent_action, sizeof(s_state.overtake_agent_action), action);
        if (!preserve_note) {
            copy_str(s_state.overtake_agent_note, sizeof(s_state.overtake_agent_note), note);
        }
    }
    xSemaphoreGive(s_lock);
}

void arc_state_set_voice_config(bool configured)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.voice_configured = configured;
    xSemaphoreGive(s_lock);
}

void arc_state_set_voice(arc_voice_state_t state, bool connected, bool muted,
                         const char *personality, const char *detail)
{
    arc_state_set_voice_status(state, ARC_VOICE_TURN_IDLE, connected, muted, personality, detail);
}

arc_voice_turn_t arc_state_set_voice_status(arc_voice_state_t state, arc_voice_turn_t turn, bool connected, bool muted,
                                             const char *personality, const char *detail)
{
    if (!s_lock) {
        return ARC_VOICE_TURN_IDLE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.voice_state = state;
    s_state.voice_connected = connected;
    s_state.voice_muted = muted;
    const bool allows_turn = state == ARC_VOICE_LISTENING || state == ARC_VOICE_WAKING || state == ARC_VOICE_DESKTOP;
    if (!connected || muted || s_state.voice_paused || arc_state_is_standby() ||
        !allows_turn || (turn != ARC_VOICE_TURN_HEARING && turn != ARC_VOICE_TURN_PROCESSING)) {
        turn = ARC_VOICE_TURN_IDLE;
    }
    s_state.voice_turn = turn;
    if (voice_dismisses_completion_locked()) {
        s_state.overtake_completion_pending = false;
    }
    if (personality && personality[0]) {
        copy_str(s_state.voice_personality, sizeof(s_state.voice_personality), personality);
    }
    if (detail) {
        copy_str(s_state.voice_detail, sizeof(s_state.voice_detail), detail);
    }
    xSemaphoreGive(s_lock);
    return turn;
}

void arc_state_clear_voice_turn(void)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.voice_turn = ARC_VOICE_TURN_IDLE;
    xSemaphoreGive(s_lock);
}

void arc_state_set_voice_muted(bool muted)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.voice_muted = muted;
    if (muted) {
        s_state.voice_turn = ARC_VOICE_TURN_IDLE;
    } else if (voice_dismisses_completion_locked()) {
        s_state.overtake_completion_pending = false;
    }
    xSemaphoreGive(s_lock);
}

void arc_state_set_voice_paused(bool paused)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.voice_paused = paused;
    if (paused) {
        s_state.voice_turn = ARC_VOICE_TURN_IDLE;
    }
    xSemaphoreGive(s_lock);
}

void arc_state_set_voice_aec(bool active)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.voice_aec_active = active;
    xSemaphoreGive(s_lock);
}

void arc_state_record_voice_tx(void)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.voice_tx_frames++;
    xSemaphoreGive(s_lock);
}

void arc_state_record_voice_rx(void)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.voice_rx_frames++;
    xSemaphoreGive(s_lock);
}

void arc_state_reset_voice_counters(void)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.voice_tx_frames = 0;
    s_state.voice_rx_frames = 0;
    xSemaphoreGive(s_lock);
}

void arc_state_set_spk_levels(uint16_t rms, uint16_t bass, uint16_t mid, uint16_t high)
{
    atomic_store_explicit(&s_spk_rms, rms, memory_order_relaxed);
    atomic_store_explicit(&s_spk_bass, bass, memory_order_relaxed);
    atomic_store_explicit(&s_spk_mid, mid, memory_order_relaxed);
    atomic_store_explicit(&s_spk_high, high, memory_order_relaxed);
    atomic_fetch_add_explicit(&s_spk_seq, 1, memory_order_release);
}

void arc_state_set_mic_levels(uint16_t rms, uint16_t bass, uint16_t mid, uint16_t high)
{
    atomic_store_explicit(&s_mic_rms, rms, memory_order_relaxed);
    atomic_store_explicit(&s_mic_bass, bass, memory_order_relaxed);
    atomic_store_explicit(&s_mic_mid, mid, memory_order_relaxed);
    atomic_store_explicit(&s_mic_high, high, memory_order_relaxed);
    atomic_fetch_add_explicit(&s_mic_seq, 1, memory_order_release);
}

void arc_state_get_voice_levels(arc_voice_levels_t *out)
{
    if (!out) {
        return;
    }
    out->spk_seq = (uint32_t)atomic_load_explicit(&s_spk_seq, memory_order_acquire);
    out->spk_rms = (uint16_t)atomic_load_explicit(&s_spk_rms, memory_order_relaxed);
    out->spk_bass = (uint16_t)atomic_load_explicit(&s_spk_bass, memory_order_relaxed);
    out->spk_mid = (uint16_t)atomic_load_explicit(&s_spk_mid, memory_order_relaxed);
    out->spk_high = (uint16_t)atomic_load_explicit(&s_spk_high, memory_order_relaxed);
    out->mic_seq = (uint32_t)atomic_load_explicit(&s_mic_seq, memory_order_acquire);
    out->mic_rms = (uint16_t)atomic_load_explicit(&s_mic_rms, memory_order_relaxed);
    out->mic_bass = (uint16_t)atomic_load_explicit(&s_mic_bass, memory_order_relaxed);
    out->mic_mid = (uint16_t)atomic_load_explicit(&s_mic_mid, memory_order_relaxed);
    out->mic_high = (uint16_t)atomic_load_explicit(&s_mic_high, memory_order_relaxed);
}

void arc_state_set_battery(bool present, bool ready, uint16_t percent, uint16_t mv, int16_t ma, float temp_c)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.battery_present = present;
    s_state.battery_ready = ready;
    s_state.battery_percent = percent;
    s_state.battery_mv = mv;
    s_state.battery_ma = ma;
    s_state.battery_temp_c = temp_c;
    xSemaphoreGive(s_lock);
}

void arc_state_set_ble(arc_ble_state_t state, uint8_t bonds)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.ble_state = state;
    s_state.ble_bonds = bonds;
    xSemaphoreGive(s_lock);
}

void arc_state_set_ota(bool active, uint8_t percent, const char *detail)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.ota_active = active;
    s_state.ota_percent = (percent > 100U) ? 100U : percent;
    if (detail) {
        strlcpy(s_state.ota_detail, detail, sizeof(s_state.ota_detail));
    } else if (!active) {
        s_state.ota_detail[0] = '\0';
    }
    xSemaphoreGive(s_lock);
}

void arc_state_set_system(uint32_t uptime_s, uint32_t free_internal_kb, uint32_t free_psram_kb)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.uptime_s = uptime_s;
    s_state.free_internal_kb = free_internal_kb;
    s_state.free_psram_kb = free_psram_kb;
    xSemaphoreGive(s_lock);
}

bool arc_state_is_overtake_active(void)
{
    if (!s_lock) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool active = arc_overtake_is_active_state(s_state.overtake_state);
    xSemaphoreGive(s_lock);
    return active;
}

bool arc_state_is_voice_live(void)
{
    if (!s_lock) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool live = arc_voice_is_live(&s_state);
    xSemaphoreGive(s_lock);
    return live;
}

static void action_set(uint_fast32_t bit)
{
    atomic_fetch_or(&s_actions, bit);
}

static bool action_consume(uint_fast32_t bit)
{
    return (atomic_fetch_and(&s_actions, ~bit) & bit) != 0;
}

void arc_action_request_overtake_abort(void) { action_set(ACTION_OVERTAKE_ABORT); arc_overtake_notify(); }
bool arc_action_overtake_abort_pending(void) { return (atomic_load(&s_actions) & ACTION_OVERTAKE_ABORT) != 0; }
bool arc_action_consume_overtake_abort(void) { return action_consume(ACTION_OVERTAKE_ABORT); }

void arc_action_request_overtake_retry(void) { action_set(ACTION_OVERTAKE_RETRY); arc_overtake_notify(); }
bool arc_action_consume_overtake_retry(void) { return action_consume(ACTION_OVERTAKE_RETRY); }

void arc_action_request_ui_page_toggle(void) { action_set(ACTION_UI_PAGE_TOGGLE); }
bool arc_action_consume_ui_page_toggle(void) { return action_consume(ACTION_UI_PAGE_TOGGLE); }

static void request_voice_cmd(arc_voice_cmd_t cmd)
{
    atomic_store(&s_voice_cmd, (int)cmd);
    arc_voice_notify();
}

void arc_action_request_voice_start(void) { request_voice_cmd(ARC_VOICE_CMD_START); }
void arc_action_request_voice_stop(void) { request_voice_cmd(ARC_VOICE_CMD_STOP); }
void arc_action_request_voice_pause(void) { request_voice_cmd(ARC_VOICE_CMD_PAUSE); }
arc_voice_cmd_t arc_action_consume_voice_cmd(void)
{
    return (arc_voice_cmd_t)atomic_exchange(&s_voice_cmd, (int)ARC_VOICE_CMD_NONE);
}

void arc_action_request_voice_mute_toggle(void) { action_set(ACTION_VOICE_MUTE_TOGGLE); arc_voice_notify(); }
bool arc_action_consume_voice_mute_toggle(void) { return action_consume(ACTION_VOICE_MUTE_TOGGLE); }

void arc_action_request_voice_start_listening(void) { action_set(ACTION_VOICE_START_LISTENING); arc_voice_notify(); }
bool arc_action_consume_voice_start_listening(void) { return action_consume(ACTION_VOICE_START_LISTENING); }

void arc_action_request_voice_interrupt(void) { action_set(ACTION_VOICE_INTERRUPT); arc_voice_notify(); }
bool arc_action_consume_voice_interrupt(void) { return action_consume(ACTION_VOICE_INTERRUPT); }

void arc_prefs_get(arc_prefs_t *out)
{
    if (!out) {
        return;
    }
    if (!s_lock) {
        out->volume = DEFAULT_PREF_VOLUME;
        out->brightness = DEFAULT_PREF_BRIGHTNESS;
        out->auto_sleep_sec = DEFAULT_PREF_AUTO_SLEEP_SEC;
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_prefs;
    xSemaphoreGive(s_lock);
}

void arc_prefs_set(uint8_t volume, uint8_t brightness, uint16_t auto_sleep_sec, bool mark_dirty)
{
    if (volume > 100U) {
        volume = 100U;
    }
    if (brightness < MIN_PREF_BRIGHTNESS) {
        brightness = MIN_PREF_BRIGHTNESS;
    } else if (brightness > 100U) {
        brightness = 100U;
    }
    if (!s_lock) {
        s_prefs.volume = volume;
        s_prefs.brightness = brightness;
        s_prefs.auto_sleep_sec = auto_sleep_sec;
        if (mark_dirty) {
            atomic_store(&s_prefs_dirty, true);
        }
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool changed = (s_prefs.volume != volume) ||
                   (s_prefs.brightness != brightness) ||
                   (s_prefs.auto_sleep_sec != auto_sleep_sec);
    s_prefs.volume = volume;
    s_prefs.brightness = brightness;
    s_prefs.auto_sleep_sec = auto_sleep_sec;
    xSemaphoreGive(s_lock);
    if (mark_dirty && changed) {
        atomic_store(&s_prefs_dirty, true);
    }
}

bool arc_prefs_consume_dirty(arc_prefs_t *out)
{
    if (!atomic_exchange(&s_prefs_dirty, false)) {
        return false;
    }
    arc_prefs_get(out);
    return true;
}

void arc_state_set_standby(bool standby)
{
    atomic_store(&s_standby, standby);
    if (standby) {
        arc_state_clear_voice_turn();
    }
}
bool arc_state_is_standby(void) { return atomic_load(&s_standby); }

void arc_action_request_screen_wake(void) { action_set(ACTION_SCREEN_WAKE); }
bool arc_action_consume_screen_wake(void) { return action_consume(ACTION_SCREEN_WAKE); }

void arc_action_request_ble_pair(void) { action_set(ACTION_BLE_PAIR); }
bool arc_action_consume_ble_pair(void) { return action_consume(ACTION_BLE_PAIR); }

void arc_action_voice_primary(const arc_telemetry_t *s)
{
    if (!s) {
        return;
    }
    if (s->voice_state == ARC_VOICE_IDLE || s->voice_state == ARC_VOICE_ERROR) {
        arc_action_request_voice_start_listening();
    } else {
        arc_action_request_voice_mute_toggle();
    }
}

void arc_state_clear_voice_error(void)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_state.voice_state == ARC_VOICE_ERROR && !s_state.voice_connected) {
        s_state.voice_state = ARC_VOICE_OFF;
        copy_str(s_state.voice_detail, sizeof(s_state.voice_detail), "Tap Voice or BOOT");
    }
    if (s_state.provisioned) {
        s_state.boot_error[0] = '\0';
    }
    xSemaphoreGive(s_lock);
}

static const char *reset_reason_tag(esp_reset_reason_t reason)
{
    switch (reason) {
    case ESP_RST_PANIC: return "PANIC";
    case ESP_RST_INT_WDT: return "INT_WDT";
    case ESP_RST_TASK_WDT: return "TASK_WDT";
    case ESP_RST_WDT: return "WDT";
    case ESP_RST_BROWNOUT: return "BROWNOUT";
    default: return NULL;
    }
}

void arc_crash_mark(const char *stage)
{
    s_crash_crumb.magic = CRASH_CRUMB_MAGIC;
    copy_str(s_crash_crumb.stage, sizeof(s_crash_crumb.stage), stage ? stage : "?");
}

void arc_crash_capture_boot_reason(void)
{
    const char *tag = reset_reason_tag(esp_reset_reason());
    char prev_stage[32] = "unknown";
    if (s_crash_crumb.magic == CRASH_CRUMB_MAGIC && s_crash_crumb.stage[0]) {
        copy_str(prev_stage, sizeof(prev_stage), s_crash_crumb.stage);
    }
    arc_crash_mark("boot");
    if (!tag || !s_lock) {
        return;
    }
    char msg[64];
    snprintf(msg, sizeof(msg), "RST:%s @ %s", tag, prev_stage);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    copy_str(s_state.boot_error, sizeof(s_state.boot_error), msg);
    xSemaphoreGive(s_lock);
}
