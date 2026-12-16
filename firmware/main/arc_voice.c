#include "arc.h"
#include "arc_audio.h"
#include "arc_protocol.h"
#include "arc_state.h"
#include "arc_util.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_log.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define VOICE_TASK_STACK 12288U
#define VOICE_TASK_PRIORITY 5
#define VOICE_TASK_CAPS ARC_PSRAM_CAPS
#define WS_TASK_STACK 12288U
#define WS_TASK_PRIORITY 6
#define WS_BUFFER_SIZE 2048
#define WS_SEND_TIMEOUT_MS 3500U
#define WS_CLOSE_TIMEOUT_MS 1500U
#define WS_NETWORK_TIMEOUT_MS 4000
#define WS_PING_INTERVAL_SEC 3600U /* App-level JSON ping/pong runs every 10 s; skip redundant WS control PING lock contention. */
#define MAX_CAPTURE_BURST_PER_PASS 4U
#define AUTO_START_DELAY_MS 1500LL
#define RX_IDLE_TIMEOUT_MS 35000LL
#define VOICE_START_INTENT_MS 75000LL
#define VOICE_RETRY_RESET_MS 30000LL
#define CAPTURE_BACKLOG_SLOTS 8U
#define CAPTURE_STALE_MS 500LL
#define VOICE_RELEASED_STANDBY_MS 10000LL
#define VOICE_INTERRUPT_DROP_MS 400LL
#define VOICE_SPEECH_RMS_THRESHOLD 140U
#define WS_SLOW_SEND_LOG_MS 250LL
#define RX_BUFFER_SIZE 2048U
#define WS_CLOSE_CODE_BYTES 2U
#define VOICE_START_TIMEOUT "Voice start timed out"
#define DEFAULT_PERSONALITY "Jarvis"

typedef struct {
    uint32_t epoch;
    int64_t created_ms;
    int16_t pcm[ARC_VOICE_FRAME_SAMPLES];
} capture_slot_t;

typedef struct {
    bool pending;
    uint32_t epoch;
    bool capture;
    bool playback;
    bool echo_cw;
    uint32_t cw;
    bool echo_pw;
    uint32_t pw;
} pending_config_t;

typedef struct {
    /* main.c's static provisioning: loaded once before arc_voice_start() and never modified. */
    const arc_provisioning_t *prov;

    SemaphoreHandle_t lock;
    TaskHandle_t task_handle;
    esp_websocket_client_handle_t client;

    bool active;
    bool standby_paused;
    bool ready;
    bool configured;
    bool capture_enabled;
    bool playback_enabled;
    bool muted;
    bool auto_start_sent;
    bool ws_ended;
    bool permanent_failure;
    bool pending_hello;
    bool pending_pong;
    bool pending_start_listening;
    pending_config_t pending_cfg;

    int64_t ready_at_ms;
    int64_t last_rx_ms;
    int64_t cap_window_full_since_ms;
    arc_voice_state_t assistant_state;
    arc_voice_turn_t assistant_turn;
    int64_t turn_started_ms;
    bool saw_speaking;
    bool pending_eco_standby;
    bool overtake_prep_latched;
    int64_t overtake_prep_until_ms;
    int64_t released_since_ms;
    int64_t listening_since_ms;
    int64_t last_activity_ms;

    /* Only voice_task changes the start intent and retry budget. */
    bool want_voice;
    unsigned wss_retries;
    int64_t voice_start_until_ms;
    int64_t retry_at_ms;
    int64_t lease_ready_at_ms;

    uint32_t active_epoch;
    uint32_t interrupted_epoch;
    int64_t interrupt_drop_until_ms;
    uint32_t capture_window;
    uint32_t capture_sent;
    uint32_t capture_acked;
    uint32_t playback_acked;
    uint32_t playback_ack_sent;
    uint32_t cap_drop_overflow;
    uint32_t cap_drop_stale;
    uint32_t play_drop_enqueue;

    char personality[32];
    char assistant_detail[64];
    char last_error[64];

    capture_slot_t *cap_ring;
    capture_slot_t tx_scratch;
    size_t cap_head;
    size_t cap_tail;
    size_t cap_count;

    uint8_t *rx_buf;
    size_t rx_expected;
    size_t rx_received;
    uint8_t rx_opcode;
} voice_ctx_t;

static const char *TAG = "arc_voice";
static voice_ctx_t *s_voice;
/* Smallest arc_ws stack high-water mark (bytes) seen this session; kept after the task exits. */
static atomic_uint_fast32_t s_ws_stack_hwm;

uint32_t arc_voice_ws_stack_hwm(void)
{
    return (uint32_t)atomic_load(&s_ws_stack_hwm);
}

/* Call only from arc_ws (the WS event handler), the sole writer while a session runs. */
static void record_ws_stack_hwm(void)
{
    uint_fast32_t hwm = (uint_fast32_t)(uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t));
    uint_fast32_t prev = atomic_load(&s_ws_stack_hwm);
    if (prev == 0 || hwm < prev) {
        atomic_store(&s_ws_stack_hwm, hwm);
    }
}

static void wake_voice_task(voice_ctx_t *v)
{
    if (v && v->task_handle) {
        xTaskNotifyGive(v->task_handle);
    }
}

void arc_voice_notify(void)
{
    wake_voice_task(s_voice);
}

static arc_voice_state_t parse_assistant_state(const char *state)
{
    if (!state) {
        return ARC_VOICE_IDLE;
    }
    if (strcmp(state, "idle") == 0) return ARC_VOICE_IDLE;
    if (strcmp(state, "starting") == 0) return ARC_VOICE_STARTING;
    if (strcmp(state, "listening") == 0) return ARC_VOICE_LISTENING;
    if (strcmp(state, "speaking") == 0) return ARC_VOICE_SPEAKING;
    if (strcmp(state, "sleeping") == 0) return ARC_VOICE_SLEEPING;
    if (strcmp(state, "waking") == 0) return ARC_VOICE_WAKING;
    if (strcmp(state, "reconnecting") == 0) return ARC_VOICE_RECONNECTING;
    if (strcmp(state, "switching") == 0) return ARC_VOICE_SWITCHING;
    if (strcmp(state, "desktop_control") == 0 ||
        strcmp(state, "overtake_direct_control") == 0) return ARC_VOICE_DESKTOP;
    if (strcmp(state, "error") == 0) return ARC_VOICE_ERROR;
    return ARC_VOICE_READY;
}

/* Only voice_task calls ws_send_*; no extra TX mutex or cross-task WS lock contention. */
static bool ws_send_text(voice_ctx_t *v, const char *text)
{
    if (!v || !v->client || !text || !esp_websocket_client_is_connected(v->client)) {
        return false;
    }
    int len = (int)strlen(text);
    int64_t t0 = arc_now_ms();
    int sent = esp_websocket_client_send_text(v->client, text, len, pdMS_TO_TICKS(WS_SEND_TIMEOUT_MS));
    int64_t dt = arc_now_ms() - t0;
    if (dt >= WS_SLOW_SEND_LOG_MS) {
        ESP_LOGW(TAG, "Slow WS text send (%lld ms, len=%d, sent=%d)", (long long)dt, len, sent);
    }
    return sent == len;
}

static bool ws_send_bin(voice_ctx_t *v, const void *data, size_t len)
{
    if (!v || !v->client || !data || len == 0 || !esp_websocket_client_is_connected(v->client)) {
        return false;
    }
    int64_t t0 = arc_now_ms();
    int sent = esp_websocket_client_send_bin(v->client, (const char *)data, (int)len,
                                             pdMS_TO_TICKS(WS_SEND_TIMEOUT_MS));
    int64_t dt = arc_now_ms() - t0;
    if (dt >= WS_SLOW_SEND_LOG_MS) {
        ESP_LOGW(TAG, "Slow WS bin send (%lld ms, len=%u, sent=%d)", (long long)dt, (unsigned)len, sent);
    }
    return sent == (int)len;
}

static bool ws_send_json_obj(voice_ctx_t *v, cJSON *obj)
{
    if (!obj) {
        return false;
    }
    char *json = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    if (!json) {
        return false;
    }
    bool ok = ws_send_text(v, json);
    cJSON_free(json);
    return ok;
}

static bool send_hello(voice_ctx_t *v, bool muted)
{
    cJSON *msg = cJSON_CreateObject();
    if (!msg) {
        return false;
    }
    cJSON_AddStringToObject(msg, "type", "hello");
    cJSON_AddNumberToObject(msg, "version", 1);
    cJSON_AddStringToObject(msg, "token", v->prov->voice_token);
    cJSON_AddStringToObject(msg, "device", "Jarvis Arc");
    cJSON_AddStringToObject(msg, "mode", "audio");
    cJSON_AddNumberToObject(msg, "capture_window", ARC_VOICE_WINDOW);
    cJSON_AddNumberToObject(msg, "playback_window", ARC_VOICE_WINDOW);
    cJSON_AddBoolToObject(msg, "assistant_status", true);
    cJSON_AddBoolToObject(msg, "turn_feedback", true);
    cJSON_AddBoolToObject(msg, "overtake_status", true);
    cJSON_AddBoolToObject(msg, "overtake_progress", true);
    cJSON_AddBoolToObject(msg, "muted", muted);
    return ws_send_json_obj(v, msg);
}

static bool send_configured(voice_ctx_t *v, const pending_config_t *cfg)
{
    cJSON *msg = cJSON_CreateObject();
    if (!msg) {
        return false;
    }
    cJSON_AddStringToObject(msg, "type", "configured");
    cJSON_AddNumberToObject(msg, "epoch", (double)cfg->epoch);
    if (cfg->echo_cw) {
        cJSON_AddNumberToObject(msg, "capture_window", (double)cfg->cw);
    }
    if (cfg->echo_pw) {
        cJSON_AddNumberToObject(msg, "playback_window", (double)cfg->pw);
    }
    return ws_send_json_obj(v, msg);
}

static bool send_playback_ack(voice_ctx_t *v, uint32_t epoch, uint32_t frames)
{
    char buf[96];
    snprintf(buf, sizeof(buf),
             "{\"type\":\"ack\",\"direction\":\"playback\",\"epoch\":%lu,\"frames\":%lu}",
             (unsigned long)epoch, (unsigned long)frames);
    return ws_send_text(v, buf);
}

static void pop_capture_front_locked(voice_ctx_t *v)
{
    if (v->cap_count > 0) {
        v->cap_head = (v->cap_head + 1U) % CAPTURE_BACKLOG_SLOTS;
        v->cap_count--;
    }
}

static void flush_capture_ring_locked(voice_ctx_t *v)
{
    v->cap_head = 0;
    v->cap_tail = 0;
    v->cap_count = 0;
}

static void zero_queued_capture_locked(voice_ctx_t *v)
{
    for (size_t i = 0; i < v->cap_count; ++i) {
        size_t idx = (v->cap_head + i) % CAPTURE_BACKLOG_SLOTS;
        memset(v->cap_ring[idx].pcm, 0, ARC_VOICE_FRAME_BYTES);
    }
}

static void on_audio_capture(uint32_t epoch, const int16_t *pcm, size_t bytes, void *ctx)
{
    voice_ctx_t *v = (voice_ctx_t *)ctx;
    if (!v || !pcm || bytes != ARC_VOICE_FRAME_BYTES || !v->cap_ring) {
        return;
    }
    bool notify = false;
    xSemaphoreTake(v->lock, portMAX_DELAY);
    if (v->active && v->configured && v->capture_enabled && epoch == v->active_epoch) {
        if (v->cap_count == CAPTURE_BACKLOG_SLOTS) {
            pop_capture_front_locked(v);
            v->cap_drop_overflow++;
        }
        v->cap_ring[v->cap_tail].epoch = epoch;
        v->cap_ring[v->cap_tail].created_ms = arc_now_ms();
        if (v->muted) {
            memset(v->cap_ring[v->cap_tail].pcm, 0, ARC_VOICE_FRAME_BYTES);
        } else {
            memcpy(v->cap_ring[v->cap_tail].pcm, pcm, ARC_VOICE_FRAME_BYTES);
        }
        v->cap_tail = (v->cap_tail + 1U) % CAPTURE_BACKLOG_SLOTS;
        v->cap_count++;
        notify = true;
    }
    xSemaphoreGive(v->lock);
    if (notify) {
        wake_voice_task(v);
    }
}

static void on_audio_playback_ack(uint32_t epoch, void *ctx)
{
    voice_ctx_t *v = (voice_ctx_t *)ctx;
    if (!v) {
        return;
    }
    bool notify = false;
    xSemaphoreTake(v->lock, portMAX_DELAY);
    if (v->active && v->configured && v->playback_enabled && epoch == v->active_epoch) {
        v->playback_acked++;
        notify = true;
    }
    xSemaphoreGive(v->lock);
    if (notify) {
        wake_voice_task(v);
    }
}

static void reset_voice_turn_locked(voice_ctx_t *v)
{
    v->assistant_turn = ARC_VOICE_TURN_IDLE;
    arc_state_clear_voice_turn();
}

static void set_error_locked(voice_ctx_t *v, const char *message)
{
    reset_voice_turn_locked(v);
    if (!v->last_error[0] && message && message[0]) {
        strlcpy(v->last_error, message, sizeof(v->last_error));
    }
}

static void record_ws_error_locked(voice_ctx_t *v, const esp_websocket_event_data_t *data)
{
    if (!data) {
        return;
    }
    int http_status = data->error_handle.esp_ws_handshake_status_code;
    if (arc_voice_ws_rejected(http_status, data->close_status_code, NULL)) {
        v->permanent_failure = true;
    }
    if (http_status >= 400) {
        char buf[64];
        snprintf(buf, sizeof(buf), "WS HTTP %d", http_status);
        set_error_locked(v, buf);
        return;
    }
    if (data->close_status_code != 0) {
        char buf[64];
        snprintf(buf, sizeof(buf), "Server closed (%d)", data->close_status_code);
        set_error_locked(v, buf);
        return;
    }
    switch (data->error_handle.error_type) {
    case WEBSOCKET_ERROR_TYPE_TCP_TRANSPORT:
        if (data->error_handle.esp_tls_cert_verify_flags != 0) {
            v->permanent_failure = true;
            set_error_locked(v, "TLS cert verify failed");
        } else if (v->last_error[0]) {
            break;
        } else if (data->error_handle.esp_tls_last_esp_err != ESP_OK) {
            char buf[64];
            if (data->error_handle.esp_tls_stack_err != 0) {
                snprintf(buf, sizeof(buf), "TLS 0x%x/-0x%x",
                         (unsigned)data->error_handle.esp_tls_last_esp_err,
                         (unsigned)data->error_handle.esp_tls_stack_err);
            } else {
                snprintf(buf, sizeof(buf), "TLS err 0x%x/%d",
                         (unsigned)data->error_handle.esp_tls_last_esp_err,
                         data->error_handle.esp_transport_sock_errno);
            }
            set_error_locked(v, buf);
        } else if (data->error_handle.esp_transport_sock_errno == 0 &&
                   data->error_handle.esp_tls_stack_err == 0) {
            set_error_locked(v, "WS write timeout");
        } else {
            char buf[64];
            snprintf(buf, sizeof(buf), "TCP err=%d tls=%d",
                     data->error_handle.esp_transport_sock_errno,
                     data->error_handle.esp_tls_stack_err);
            set_error_locked(v, buf);
        }
        break;
    case WEBSOCKET_ERROR_TYPE_HANDSHAKE:
        set_error_locked(v, "WS handshake failed");
        break;
    case WEBSOCKET_ERROR_TYPE_SERVER_CLOSE:
        set_error_locked(v, "Server closed voice");
        break;
    case WEBSOCKET_ERROR_TYPE_PONG_TIMEOUT:
        set_error_locked(v, "Voice ping timeout");
        break;
    default:
        break;
    }
}

static void handle_ws_close(voice_ctx_t *v, const uint8_t *payload, size_t size)
{
    unsigned code = 0;
    char detail[64] = {0};
    /* ESP WebSocket Client publishes DATA before decoding close_status_code. */
    if (size >= WS_CLOSE_CODE_BYTES) {
        code = ((unsigned)payload[0] << 8) | payload[1];
        arc_sanitize_text(detail, sizeof(detail), payload + WS_CLOSE_CODE_BYTES, size - WS_CLOSE_CODE_BYTES);
    }

    xSemaphoreTake(v->lock, portMAX_DELAY);
    v->permanent_failure |= arc_voice_ws_rejected(0, (int)code, detail);
    v->ws_ended = true;
    set_error_locked(v, detail);
    xSemaphoreGive(v->lock);
    ESP_LOGW(TAG, "WS CLOSE frame received (code=%u len=%u)", code, (unsigned)size);
    wake_voice_task(v);
}

static uint16_t progress_step(const cJSON *msg, const char *key)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(msg, key);
    return cJSON_IsNumber(item) && item->valueint >= 0 && item->valueint <= UINT16_MAX
               ? (uint16_t)item->valueint : 0;
}

static void handle_overtake_status(voice_ctx_t *v, const cJSON *msg)
{
    const cJSON *ep = cJSON_GetObjectItemCaseSensitive(msg, "epoch");
    const char *state = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(msg, "state"));
    if (!cJSON_IsNumber(ep) || ep->valueint < 1 || !state) {
        return;
    }
    uint32_t epoch = (uint32_t)ep->valueint;
    bool arm = (strcmp(state, "starting") == 0 || strcmp(state, "waiting") == 0);
    bool clear = (strcmp(state, "paired") == 0 || strcmp(state, "stopping") == 0 ||
                  strcmp(state, "ended") == 0 || strcmp(state, "off") == 0);
    if (!arm && !clear) {
        return;
    }

    bool trigger_usb_window = false;
    bool cleared = false;
    xSemaphoreTake(v->lock, portMAX_DELAY);
    bool epoch_ok = v->active &&
                    ((v->configured && epoch == v->active_epoch && (v->capture_enabled || v->playback_enabled)) ||
                     (!v->configured && v->pending_cfg.epoch != 0 && epoch == v->pending_cfg.epoch &&
                      (v->pending_cfg.capture || v->pending_cfg.playback)));
    if (epoch_ok) {
        if (arm) {
            if (!v->overtake_prep_latched) {
                v->overtake_prep_latched = true;
                v->overtake_prep_until_ms = arc_now_ms() + (int64_t)OVERTAKE_USB_DEFAULT_WINDOW_MS;
                trigger_usb_window = true;
            }
        } else if (v->overtake_prep_latched) {
            v->overtake_prep_latched = false;
            v->overtake_prep_until_ms = 0;
            cleared = true;
        }
    }
    xSemaphoreGive(v->lock);

    if (trigger_usb_window) {
        ESP_LOGI(TAG, "Overtake prep armed (%s, %us window)", state,
                 (unsigned)(OVERTAKE_USB_DEFAULT_WINDOW_MS / 1000U));
        arc_power_request_overtake_usb_window();
    } else if (cleared) {
        ESP_LOGI(TAG, "Overtake prep cleared (%s)", state);
    }
}

static void handle_overtake_progress(const cJSON *msg)
{
    static const char *const statuses[] = {
        [ARC_AGENT_IDLE] = "idle",
        [ARC_AGENT_THINKING] = "thinking",
        [ARC_AGENT_RUNNING] = "running",
        [ARC_AGENT_RETRYING] = "retrying",
        [ARC_AGENT_COMPLETED] = "completed",
        [ARC_AGENT_FAILED] = "failed",
        [ARC_AGENT_CANCELLED] = "cancelled",
    };
    const char *status = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(msg, "status"));
    if (!status) {
        return;
    }
    for (size_t i = 0; i < sizeof(statuses) / sizeof(statuses[0]); ++i) {
        if (strcmp(status, statuses[i]) == 0) {
            const char *action = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(msg, "action"));
            const char *note = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(msg, "note"));
            char clean_action[sizeof(((arc_telemetry_t *)0)->overtake_agent_action)];
            char clean_note[sizeof(((arc_telemetry_t *)0)->overtake_agent_note)];
            arc_sanitize_text(clean_action, sizeof(clean_action),
                              (const uint8_t *)action, action ? strlen(action) : 0);
            arc_sanitize_text(clean_note, sizeof(clean_note), (const uint8_t *)note, note ? strlen(note) : 0);
            arc_state_set_overtake_progress((arc_overtake_agent_status_t)i, progress_step(msg, "step"),
                                             progress_step(msg, "max_steps"), clean_action, clean_note);
            return;
        }
    }
}

static void handle_text_message(voice_ctx_t *v, const char *text)
{
    cJSON *msg = cJSON_Parse(text);
    if (!msg || !cJSON_IsObject(msg)) {
        cJSON_Delete(msg);
        return;
    }
    const cJSON *type_obj = cJSON_GetObjectItemCaseSensitive(msg, "type");
    if (!cJSON_IsString(type_obj)) {
        cJSON_Delete(msg);
        return;
    }
    const char *type = type_obj->valuestring;
    bool notify = false;

    if (strcmp(type, "ping") == 0) {
        xSemaphoreTake(v->lock, portMAX_DELAY);
        if (v->active) {
            v->pending_pong = true;
            notify = true;
        }
        xSemaphoreGive(v->lock);
    } else if (strcmp(type, "pong") == 0) {
        /* Heartbeat reply; last_rx_ms already updated. */
    } else if (strcmp(type, "ready") == 0) {
        const cJSON *ver = cJSON_GetObjectItemCaseSensitive(msg, "version");
        const cJSON *sr = cJSON_GetObjectItemCaseSensitive(msg, "sample_rate");
        const cJSON *fs = cJSON_GetObjectItemCaseSensitive(msg, "frame_samples");
        bool valid = cJSON_IsNumber(ver) && ver->valueint == 1 &&
                     cJSON_IsNumber(sr) && sr->valueint == (int)ARC_VOICE_SAMPLE_RATE &&
                     cJSON_IsNumber(fs) && fs->valueint == (int)ARC_VOICE_FRAME_SAMPLES;
        if (valid) {
            arc_crash_mark("voice_live");
            xSemaphoreTake(v->lock, portMAX_DELAY);
            if (v->active && !v->ws_ended) {
                v->ready = true;
                v->ready_at_ms = arc_now_ms();
                v->auto_start_sent = false;
                arc_state_set_voice(ARC_VOICE_READY, true, v->muted, v->personality, "Connected");
            }
            xSemaphoreGive(v->lock);
        } else {
            xSemaphoreTake(v->lock, portMAX_DELAY);
            set_error_locked(v, "Incompatible voice format");
            v->permanent_failure = true;
            v->ws_ended = true;
            notify = true;
            xSemaphoreGive(v->lock);
        }
    } else if (strcmp(type, "configure") == 0) {
        const cJSON *ep = cJSON_GetObjectItemCaseSensitive(msg, "epoch");
        const cJSON *cap = cJSON_GetObjectItemCaseSensitive(msg, "capture");
        const cJSON *play = cJSON_GetObjectItemCaseSensitive(msg, "playback");
        const cJSON *cw = cJSON_GetObjectItemCaseSensitive(msg, "capture_window");
        const cJSON *pw = cJSON_GetObjectItemCaseSensitive(msg, "playback_window");
        if (cJSON_IsNumber(ep) && ep->valueint >= 1 && cJSON_IsBool(cap) && cJSON_IsBool(play)) {
            uint32_t epoch = (uint32_t)ep->valueint;
            bool want_cap = cJSON_IsTrue(cap);
            bool want_play = cJSON_IsTrue(play);
            bool has_cw = cJSON_IsNumber(cw) && cw->valueint >= 4 && cw->valueint <= (int)ARC_VOICE_WINDOW;
            bool has_pw = cJSON_IsNumber(pw) && pw->valueint >= 4 && pw->valueint <= (int)ARC_VOICE_WINDOW;

            xSemaphoreTake(v->lock, portMAX_DELAY);
            if (v->active) {
                v->configured = false;
                v->capture_enabled = false;
                v->playback_enabled = false;
                flush_capture_ring_locked(v);
                v->pending_cfg.pending = true;
                v->pending_cfg.epoch = epoch;
                v->pending_cfg.capture = want_cap;
                v->pending_cfg.playback = want_play;
                v->pending_cfg.echo_cw = has_cw;
                v->pending_cfg.cw = has_cw ? (uint32_t)cw->valueint : 4U;
                v->pending_cfg.echo_pw = has_pw;
                v->pending_cfg.pw = has_pw ? (uint32_t)pw->valueint : 4U;
                if (!want_cap && !want_play) {
                    reset_voice_turn_locked(v);
                }
                notify = true;
            }
            xSemaphoreGive(v->lock);
        }
    } else if (strcmp(type, "ack") == 0) {
        const cJSON *dir = cJSON_GetObjectItemCaseSensitive(msg, "direction");
        const cJSON *ep = cJSON_GetObjectItemCaseSensitive(msg, "epoch");
        const cJSON *frames = cJSON_GetObjectItemCaseSensitive(msg, "frames");
        if (cJSON_IsString(dir) && strcmp(dir->valuestring, "capture") == 0 &&
            cJSON_IsNumber(ep) && cJSON_IsNumber(frames) && frames->valueint >= 0) {
            uint32_t epoch = (uint32_t)ep->valueint;
            uint32_t acked = (uint32_t)frames->valueint;
            xSemaphoreTake(v->lock, portMAX_DELAY);
            if (epoch == v->active_epoch && acked > v->capture_acked && acked <= v->capture_sent) {
                v->capture_acked = acked;
                v->cap_window_full_since_ms = 0;
                notify = true;
            }
            xSemaphoreGive(v->lock);
        }
    } else if (strcmp(type, "clear") == 0) {
        xSemaphoreTake(v->lock, portMAX_DELAY);
        bool audio_live = v->active && !v->standby_paused;
        xSemaphoreGive(v->lock);
        if (audio_live) {
            arc_audio_clear_playback();
        }
    } else if (strcmp(type, "overtake_status") == 0) {
        handle_overtake_status(v, msg);
    } else if (strcmp(type, "overtake_progress") == 0) {
        xSemaphoreTake(v->lock, portMAX_DELAY);
        if (v->active && !v->ws_ended) {
            handle_overtake_progress(msg);
        }
        xSemaphoreGive(v->lock);
    } else if (strcmp(type, "assistant_status") == 0) {
        const cJSON *st = cJSON_GetObjectItemCaseSensitive(msg, "state");
        const cJSON *pers = cJSON_GetObjectItemCaseSensitive(msg, "personality");
        const cJSON *det = cJSON_GetObjectItemCaseSensitive(msg, "detail");
        if (cJSON_IsString(st)) {
            arc_voice_state_t mapped = parse_assistant_state(st->valuestring);
            arc_voice_turn_t turn = arc_voice_parse_turn(
                cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(msg, "turn")));
            char clean_pers[32] = {0};
            char clean_det[64] = {0};
            if (cJSON_IsString(pers)) {
                arc_sanitize_text(clean_pers, sizeof(clean_pers),
                                  (const uint8_t *)pers->valuestring, strlen(pers->valuestring));
            }
            if (cJSON_IsString(det)) {
                arc_sanitize_text(clean_det, sizeof(clean_det),
                                  (const uint8_t *)det->valuestring, strlen(det->valuestring));
            }
            xSemaphoreTake(v->lock, portMAX_DELAY);
            if (v->active && !v->ws_ended) {
                if (clean_pers[0]) {
                    strlcpy(v->personality, clean_pers, sizeof(v->personality));
                }
                strlcpy(v->assistant_detail, clean_det, sizeof(v->assistant_detail));
                int64_t now = arc_now_ms();
                arc_voice_state_t prev = v->assistant_state;
                const bool paused = v->standby_paused;
                /* The latest configure describes the lease even while its audio barrier is in flight. */
                const bool released = v->pending_cfg.epoch != 0 && !v->pending_cfg.capture && !v->pending_cfg.playback;
                if (released || paused) {
                    turn = ARC_VOICE_TURN_IDLE;
                }
                const bool show_late_err = mapped == ARC_VOICE_ERROR && !v->capture_enabled && !v->playback_enabled;
                if (!paused || show_late_err) {
                    turn = arc_state_set_voice_status(mapped, turn, true, v->muted, v->personality, clean_det);
                }
                if (!paused && arc_voice_status_is_activity(prev, v->assistant_turn, mapped, turn)) {
                    v->last_activity_ms = now;
                }
                // Hearing and processing share one hold budget until the turn goes idle.
                if (turn != ARC_VOICE_TURN_IDLE && v->assistant_turn == ARC_VOICE_TURN_IDLE) {
                    v->turn_started_ms = now;
                }
                v->assistant_state = mapped;
                v->assistant_turn = turn;
                if (mapped != ARC_VOICE_SLEEPING) {
                    v->pending_eco_standby = false;
                }
                if (mapped == ARC_VOICE_SPEAKING || mapped == ARC_VOICE_DESKTOP) {
                    v->saw_speaking = true;
                } else if (mapped == ARC_VOICE_LISTENING && prev != ARC_VOICE_LISTENING) {
                    v->listening_since_ms = now;
                } else if (mapped == ARC_VOICE_SLEEPING && !paused) {
                    v->pending_eco_standby = true;
                    notify = true;
                }
                xSemaphoreGive(v->lock);
                if (mapped != prev &&
                    (mapped == ARC_VOICE_ERROR || mapped == ARC_VOICE_SLEEPING ||
                     (mapped == ARC_VOICE_LISTENING && prev == ARC_VOICE_WAKING))) {
                    ESP_LOGI(TAG, "Assistant status -> %d (%s)", (int)mapped, clean_det);
                }
            } else {
                xSemaphoreGive(v->lock);
            }
        }
    } else if (strcmp(type, "error") == 0) {
        const cJSON *err = cJSON_GetObjectItemCaseSensitive(msg, "error");
        char clean[64] = "Server rejected voice";
        if (cJSON_IsString(err)) {
            arc_sanitize_text(clean, sizeof(clean),
                              (const uint8_t *)err->valuestring, strlen(err->valuestring));
        }
        xSemaphoreTake(v->lock, portMAX_DELAY);
        set_error_locked(v, clean);
        if (arc_voice_bridge_rejected(clean)) {
            v->permanent_failure = true;
            v->ws_ended = true;
            notify = true;
        }
        xSemaphoreGive(v->lock);
        ESP_LOGW(TAG, "Voice bridge error: %s", clean);
    }

    cJSON_Delete(msg);
    if (notify) {
        wake_voice_task(v);
    }
}

static void ws_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    (void)base;
    voice_ctx_t *v = (voice_ctx_t *)handler_args;
    esp_websocket_event_data_t *data = (esp_websocket_event_data_t *)event_data;
    if (!v) {
        return;
    }

    switch (event_id) {
    case WEBSOCKET_EVENT_CONNECTED:
        arc_crash_mark("ws_conn");
        record_ws_stack_hwm();
        xSemaphoreTake(v->lock, portMAX_DELAY);
        if (v->active) {
            v->ready = false;
            v->configured = false;
            v->rx_expected = 0;
            v->rx_received = 0;
            v->last_rx_ms = arc_now_ms();
            v->pending_hello = true;
        }
        xSemaphoreGive(v->lock);
        wake_voice_task(v);
        break;

    case WEBSOCKET_EVENT_DATA:
        if (!data || !v->rx_buf) {
            break;
        }
        xSemaphoreTake(v->lock, portMAX_DELAY);
        v->last_rx_ms = arc_now_ms();
        xSemaphoreGive(v->lock);

        if (data->op_code == WS_TRANSPORT_OPCODES_PING ||
            data->op_code == WS_TRANSPORT_OPCODES_PONG) {
            break;
        }
        if (data->payload_offset == 0) {
            v->rx_opcode = data->op_code;
            v->rx_expected = (size_t)data->payload_len;
            v->rx_received = 0;
        }
        if (data->payload_len <= 0 || (size_t)data->payload_len >= RX_BUFFER_SIZE) {
            if (data->op_code == WS_TRANSPORT_OPCODES_CLOSE) {
                handle_ws_close(v, NULL, 0);
            }
            v->rx_expected = 0;
            v->rx_received = 0;
            break;
        }
        if (data->data_len > 0 &&
            (size_t)data->payload_offset + (size_t)data->data_len <= RX_BUFFER_SIZE - 1U) {
            memcpy(v->rx_buf + data->payload_offset, data->data_ptr, (size_t)data->data_len);
            v->rx_received = (size_t)data->payload_offset + (size_t)data->data_len;
        }
        if (v->rx_received == v->rx_expected && v->rx_expected > 0) {
            if (v->rx_opcode == WS_TRANSPORT_OPCODES_BINARY) {
                bool accepted = false;
                bool dropped_interrupt = false;
                uint32_t epoch = 0;
                xSemaphoreTake(v->lock, portMAX_DELAY);
                if (v->active && !v->standby_paused && v->configured && v->playback_enabled &&
                    v->rx_expected == ARC_VOICE_FRAME_BYTES) {
                    epoch = v->active_epoch;
                    if (v->interrupted_epoch != 0 && v->interrupted_epoch == epoch &&
                        arc_now_ms() < v->interrupt_drop_until_ms) {
                        v->playback_acked++;
                        dropped_interrupt = true;
                    } else {
                        accepted = true;
                    }
                }
                xSemaphoreGive(v->lock);
                if (dropped_interrupt) {
                    wake_voice_task(v);
                } else if (accepted) {
                    if (arc_audio_enqueue_playback(epoch, v->rx_buf, ARC_VOICE_FRAME_BYTES)) {
                        arc_state_record_voice_rx();
                    } else {
                        xSemaphoreTake(v->lock, portMAX_DELAY);
                        uint32_t drops = ++v->play_drop_enqueue;
                        xSemaphoreGive(v->lock);
                        if (drops <= 3U || (drops % 25U) == 0U) {
                            ESP_LOGW(TAG, "Playback enqueue dropped (epoch=%lu drops=%lu)",
                                     (unsigned long)epoch, (unsigned long)drops);
                        }
                    }
                }
            } else if (v->rx_opcode == WS_TRANSPORT_OPCODES_TEXT) {
                v->rx_buf[v->rx_expected] = '\0';
                handle_text_message(v, (const char *)v->rx_buf);
                record_ws_stack_hwm();
            } else if (v->rx_opcode == WS_TRANSPORT_OPCODES_CLOSE) {
                handle_ws_close(v, v->rx_buf, v->rx_expected);
            }
            v->rx_expected = 0;
            v->rx_received = 0;
        }
        break;

    case WEBSOCKET_EVENT_ERROR:
        xSemaphoreTake(v->lock, portMAX_DELAY);
        reset_voice_turn_locked(v);
        record_ws_error_locked(v, data);
        {
            uint32_t c_sent = v->capture_sent;
            uint32_t c_ack = v->capture_acked;
            size_t c_q = v->cap_count;
            int64_t rx_age = arc_now_ms() - v->last_rx_ms;
            xSemaphoreGive(v->lock);
            if (data) {
                if (data->error_handle.error_type == WEBSOCKET_ERROR_TYPE_TCP_TRANSPORT) {
                    ESP_LOGW(TAG, "WS error type=%d esp=0x%x mbed=-0x%x errno=%d close=%d cap=%lu/%lu q=%u rx_age=%lldms",
                             (int)data->error_handle.error_type,
                             (unsigned)data->error_handle.esp_tls_last_esp_err,
                             (unsigned)data->error_handle.esp_tls_stack_err,
                             data->error_handle.esp_transport_sock_errno,
                             data->close_status_code,
                             (unsigned long)c_sent, (unsigned long)c_ack,
                             (unsigned)c_q, (long long)rx_age);
                } else {
                    ESP_LOGW(TAG, "WS error type=%d http=%d close=%d cap=%lu/%lu q=%u rx_age=%lldms",
                             (int)data->error_handle.error_type,
                             data->error_handle.esp_ws_handshake_status_code,
                             data->close_status_code,
                             (unsigned long)c_sent, (unsigned long)c_ack,
                             (unsigned)c_q, (long long)rx_age);
                }
            }
        }
        break;

    case WEBSOCKET_EVENT_DISCONNECTED:
    case WEBSOCKET_EVENT_CLOSED:
    case WEBSOCKET_EVENT_FINISH:
        /* DISCONNECTED can be dispatched from a sender's task; FINISH always runs on arc_ws. */
        if (event_id == WEBSOCKET_EVENT_FINISH) {
            record_ws_stack_hwm();
        }
        xSemaphoreTake(v->lock, portMAX_DELAY);
        reset_voice_turn_locked(v);
        record_ws_error_locked(v, data);
        v->ready = false;
        v->configured = false;
        v->ws_ended = true;
        {
            uint32_t c_sent = v->capture_sent;
            uint32_t c_ack = v->capture_acked;
            int64_t rx_age = arc_now_ms() - v->last_rx_ms;
            char err_snap[64];
            strlcpy(err_snap, v->last_error, sizeof(err_snap));
            xSemaphoreGive(v->lock);
            ESP_LOGW(TAG, "WS end evt=%ld close=%d err='%s' cap=%lu/%lu rx_age=%lldms",
                     (long)event_id,
                     data ? data->close_status_code : 0,
                     err_snap, (unsigned long)c_sent, (unsigned long)c_ack,
                     (long long)rx_age);
        }
        wake_voice_task(v);
        break;

    default:
        break;
    }
}

static bool voice_link_failed_locked(voice_ctx_t *v, int64_t now, bool check_capture)
{
    if (v->ws_ended) {
        set_error_locked(v, "Voice link closed");
    } else if (check_capture && v->active && v->configured && v->capture_enabled &&
               !v->pending_cfg.pending &&
               arc_capture_window_stalled(v->capture_sent, v->capture_acked, v->capture_window,
                                          v->cap_window_full_since_ms, now)) {
        ESP_LOGW(TAG, "Capture window stalled for %lld ms (sent=%lu ack=%lu)",
                 (long long)(now - v->cap_window_full_since_ms),
                 (unsigned long)v->capture_sent, (unsigned long)v->capture_acked);
        set_error_locked(v, "Voice capture stalled");
    } else if (now - v->last_rx_ms > RX_IDLE_TIMEOUT_MS) {
        set_error_locked(v, "Voice link timed out");
    } else if (!arc_tunnel_is_up()) {
        set_error_locked(v, "WireGuard link lost");
    } else {
        return false;
    }
    return true;
}

static void cancel_voice_start(voice_ctx_t *v)
{
    v->want_voice = false;
    v->wss_retries = 0;
    v->voice_start_until_ms = 0;
    v->retry_at_ms = 0;
}

static void request_voice_start(voice_ctx_t *v)
{
    v->want_voice = true;
    v->wss_retries = 0;
    v->voice_start_until_ms = arc_now_ms() + VOICE_START_INTENT_MS;
    v->retry_at_ms = 0;
}

static bool voice_has_audio_lease_locked(const voice_ctx_t *v)
{
    return v->configured && (v->capture_enabled || v->playback_enabled);
}

static void request_voice_listening(voice_ctx_t *v)
{
    xSemaphoreTake(v->lock, portMAX_DELAY);
    if (!voice_has_audio_lease_locked(v)) {
        request_voice_start(v);
        v->pending_start_listening = true;
    }
    xSemaphoreGive(v->lock);
}

static void stop_voice_session(voice_ctx_t *v, bool clean_user_stop)
{
    xSemaphoreTake(v->lock, portMAX_DELAY);
    v->active = false;
    reset_voice_turn_locked(v);
    v->standby_paused = false;
    v->ready = false;
    v->configured = false;
    v->capture_enabled = false;
    v->playback_enabled = false;
    v->pending_hello = false;
    v->pending_pong = false;
    v->pending_start_listening = false;
    v->pending_cfg.pending = false;
    v->pending_cfg.epoch = 0;
    v->overtake_prep_latched = false;
    v->overtake_prep_until_ms = 0;
    v->released_since_ms = 0;
    v->cap_window_full_since_ms = 0;
    v->assistant_detail[0] = '\0';
    uint32_t drop_ov = v->cap_drop_overflow;
    uint32_t drop_st = v->cap_drop_stale;
    uint32_t drop_pl = v->play_drop_enqueue;
    v->cap_drop_overflow = 0;
    v->cap_drop_stale = 0;
    v->play_drop_enqueue = 0;
    flush_capture_ring_locked(v);
    xSemaphoreGive(v->lock);
    if (drop_ov || drop_st || drop_pl) {
        ESP_LOGW(TAG, "Voice drops on stop: cap_overflow=%lu cap_stale=%lu play_enqueue=%lu",
                 (unsigned long)drop_ov, (unsigned long)drop_st, (unsigned long)drop_pl);
    }
    arc_state_set_voice_paused(false);
    arc_state_reset_overtake_progress();

    /* Tear down WS client first so no further WS callbacks fire during audio shutdown. */
    esp_websocket_client_handle_t client = v->client;
    v->client = NULL;
    if (client) {
        if (clean_user_stop && esp_websocket_client_is_connected(client)) {
            static const char reason[] = "Badge disconnected";
            (void)esp_websocket_client_close_with_code(client, 1000, reason, sizeof(reason) - 1,
                                                       pdMS_TO_TICKS(WS_CLOSE_TIMEOUT_MS));
        } else {
            (void)esp_websocket_client_stop(client);
        }
        (void)esp_websocket_client_destroy(client);
    }

    arc_audio_stop();

    xSemaphoreTake(v->lock, portMAX_DELAY);
    char err_copy[64];
    strlcpy(err_copy, v->last_error, sizeof(err_copy));
    bool muted = v->muted;
    bool permanent_failure = v->permanent_failure;
    xSemaphoreGive(v->lock);

    bool wg_up = arc_tunnel_is_up();
    int64_t now = arc_now_ms();
    if (clean_user_stop || permanent_failure || arc_state_is_standby() ||
        arc_voice_start_expired(v->voice_start_until_ms, now, false)) {
        cancel_voice_start(v);
    } else if (v->want_voice) {
        uint32_t retry_delay_ms = arc_voice_retry_delay_ms(v->wss_retries);
        /* Verify WireGuard before discarding an exhausted WSS retry budget. */
        if (wg_up && retry_delay_ms == 0) {
            wg_up = arc_tunnel_restore_route() == ESP_OK;
        }
        if (wg_up && retry_delay_ms == 0) {
            cancel_voice_start(v);
        } else {
            if (v->voice_start_until_ms == 0) {
                v->voice_start_until_ms = now + VOICE_START_INTENT_MS;
            }
            v->retry_at_ms = wg_up ? now + retry_delay_ms : 0;
        }
    }

    if (v->want_voice) {
        ESP_LOGI(TAG, "Voice reconnect pending (%s; %s)", err_copy, wg_up ? "WSS retry" : "waiting for WG");
        arc_state_set_voice(ARC_VOICE_CONNECTING, false, muted, DEFAULT_PERSONALITY,
                            wg_up ? "Retrying voice link" : "Waiting for WireGuard");
    } else if (clean_user_stop || !err_copy[0]) {
        arc_state_set_voice(ARC_VOICE_OFF, false, muted, DEFAULT_PERSONALITY, "Tap Voice or BOOT");
    } else {
        arc_state_set_voice(ARC_VOICE_ERROR, false, muted, DEFAULT_PERSONALITY, err_copy);
    }
    arc_crash_mark("idle");
}

static void fail_voice_session(voice_ctx_t *v, const char *error, bool permanent)
{
    xSemaphoreTake(v->lock, portMAX_DELAY);
    set_error_locked(v, error);
    v->permanent_failure |= permanent;
    xSemaphoreGive(v->lock);
    stop_voice_session(v, false);
}

static void start_voice_session(voice_ctx_t *v)
{
    arc_state_clear_voice_error();
    arc_crash_mark("voice_start");
    arc_state_reset_voice_counters();
    /* The previous arc_ws has exited (stop/destroy wait for it), so nothing else writes this now. */
    atomic_store(&s_ws_stack_hwm, 0);
    arc_state_set_voice_paused(false);
    arc_state_set_voice(ARC_VOICE_CONNECTING, false, v->muted, DEFAULT_PERSONALITY, "Dialing /phone/v1...");

    xSemaphoreTake(v->lock, portMAX_DELAY);
    v->active = true;
    v->standby_paused = false;
    v->ready = false;
    v->configured = false;
    v->capture_enabled = false;
    v->playback_enabled = false;
    v->auto_start_sent = false;
    v->ws_ended = false;
    v->permanent_failure = false;
    v->pending_hello = false;
    v->pending_pong = false;
    v->pending_start_listening = false;
    v->pending_cfg.pending = false;
    v->pending_cfg.epoch = 0;
    v->last_rx_ms = arc_now_ms();
    v->cap_window_full_since_ms = 0;
    v->lease_ready_at_ms = 0;
    v->assistant_state = ARC_VOICE_CONNECTING;
    v->assistant_turn = ARC_VOICE_TURN_IDLE;
    v->saw_speaking = false;
    v->pending_eco_standby = false;
    v->overtake_prep_latched = false;
    v->overtake_prep_until_ms = 0;
    v->released_since_ms = 0;
    v->listening_since_ms = v->last_rx_ms;
    v->last_activity_ms = v->last_rx_ms;
    v->active_epoch = 0;
    v->interrupted_epoch = 0;
    v->interrupt_drop_until_ms = 0;
    v->capture_window = 4;
    v->capture_sent = 0;
    v->capture_acked = 0;
    v->playback_acked = 0;
    v->playback_ack_sent = 0;
    v->cap_drop_overflow = 0;
    v->cap_drop_stale = 0;
    v->play_drop_enqueue = 0;
    v->assistant_detail[0] = '\0';
    v->last_error[0] = '\0';
    strlcpy(v->personality, DEFAULT_PERSONALITY, sizeof(v->personality));
    flush_capture_ring_locked(v);
    xSemaphoreGive(v->lock);

    char uri[128];
    snprintf(uri, sizeof(uri), "wss://%s:%u/phone/v1", v->prov->voice_host, (unsigned)v->prov->voice_port);

    esp_websocket_client_config_t cfg = {0};
    cfg.uri = uri;
    cfg.cert_pem = v->prov->voice_cert_pem;
    cfg.skip_cert_common_name_check = false;
    cfg.buffer_size = WS_BUFFER_SIZE;
    cfg.disable_auto_reconnect = true;
    cfg.network_timeout_ms = WS_NETWORK_TIMEOUT_MS;
    cfg.ping_interval_sec = WS_PING_INTERVAL_SEC;
    cfg.disable_pingpong_discon = true;
    cfg.task_stack = WS_TASK_STACK;
    cfg.task_prio = WS_TASK_PRIORITY;
    cfg.task_name = "arc_ws";

    arc_crash_mark("ws_init");
    esp_websocket_client_handle_t client = esp_websocket_client_init(&cfg);
    if (!client) {
        fail_voice_session(v, "WS client init failed", true);
        return;
    }
    v->client = client;
    if (esp_websocket_register_events(client, WEBSOCKET_EVENT_ANY, ws_event_handler, v) != ESP_OK) {
        fail_voice_session(v, "WS event registration failed", true);
        return;
    }

    /* Start TCP/TLS handshake first so local codec + AFE initialization (~175 ms) overlaps it. */
    arc_crash_mark("ws_start");
    if (esp_websocket_client_start(client) != ESP_OK) {
        fail_voice_session(v, "WS start failed", true);
        return;
    }

    char audio_err_msg[64] = {0};
    esp_err_t audio_err = arc_audio_start(on_audio_capture, on_audio_playback_ack, v,
                                          audio_err_msg, sizeof(audio_err_msg));
    if (audio_err != ESP_OK) {
        fail_voice_session(v, audio_err_msg[0] ? audio_err_msg : "Audio codec init failed", true);
        return;
    }
    arc_audio_set_muted(v->muted);
}

static TickType_t service_voice_start(voice_ctx_t *v)
{
    if (!v->want_voice) {
        return portMAX_DELAY;
    }
    if (arc_state_is_standby()) {
        cancel_voice_start(v);
        arc_state_set_voice(ARC_VOICE_OFF, false, v->muted, DEFAULT_PERSONALITY, "Tap Voice or BOOT");
        return portMAX_DELAY;
    }
    int64_t now = arc_now_ms();
    if (!v->prov->voice_configured || arc_voice_start_expired(v->voice_start_until_ms, now, false)) {
        cancel_voice_start(v);
        arc_state_set_voice(ARC_VOICE_ERROR, false, v->muted, DEFAULT_PERSONALITY,
                            v->prov->voice_configured ? VOICE_START_TIMEOUT : "Voice not provisioned");
        return portMAX_DELAY;
    }
    if (arc_tunnel_is_up() && now >= v->retry_at_ms && arc_tunnel_restore_route() == ESP_OK) {
        if (v->retry_at_ms != 0) {
            v->wss_retries++;
        }
        v->retry_at_ms = 0;
        start_voice_session(v);
        return 0;
    }

    int64_t wake_at_ms = v->voice_start_until_ms;
    if (arc_tunnel_is_up()) {
        if (v->retry_at_ms < wake_at_ms) {
            wake_at_ms = v->retry_at_ms;
        }
        arc_state_set_voice(ARC_VOICE_CONNECTING, false, v->muted, DEFAULT_PERSONALITY, "Retrying voice link");
    } else {
        v->retry_at_ms = 0;
        arc_state_set_voice(ARC_VOICE_CONNECTING, false, v->muted, DEFAULT_PERSONALITY, "Waiting for WireGuard");
    }
    return wake_at_ms > now ? pdMS_TO_TICKS(wake_at_ms - now) + 1U : 0;
}

/* Returns true if the session is (now or already) paused in warm standby, false if aborted or stopped. */
static bool pause_voice_session(voice_ctx_t *v, bool auto_pause)
{
    xSemaphoreTake(v->lock, portMAX_DELAY);
    int64_t now = arc_now_ms();
    if (voice_link_failed_locked(v, now, !v->standby_paused) ||
        !esp_websocket_client_is_connected(v->client)) {
        set_error_locked(v, "Voice link closed");
        xSemaphoreGive(v->lock);
        stop_voice_session(v, false);
        return false;
    }
    if (auto_pause &&
        (arc_state_is_overtake_active() ||
         (v->overtake_prep_latched && now < v->overtake_prep_until_ms) ||
         v->pending_cfg.pending || v->pending_start_listening ||
         (v->capture_enabled && v->assistant_state == ARC_VOICE_LISTENING &&
          arc_voice_turn_delays_standby(v->assistant_turn, v->turn_started_ms, now)))) {
        xSemaphoreGive(v->lock);
        return false;
    }
    bool can_pause = v->active && v->configured && !v->standby_paused;
    bool already_paused = v->standby_paused;
    bool keep_error = (v->assistant_state == ARC_VOICE_ERROR) && !v->capture_enabled && !v->playback_enabled;
    char pers[32];
    char det[64];
    bool muted = v->muted;
    strlcpy(pers, v->personality, sizeof(pers));
    strlcpy(det, v->assistant_detail, sizeof(det));
    uint32_t drop_ov = 0, drop_st = 0, drop_pl = 0;
    if (can_pause) {
        v->standby_paused = true;
        reset_voice_turn_locked(v);
        v->pending_eco_standby = false;
        v->released_since_ms = 0;
        drop_ov = v->cap_drop_overflow;
        drop_st = v->cap_drop_stale;
        drop_pl = v->play_drop_enqueue;
        v->cap_drop_overflow = 0;
        v->cap_drop_stale = 0;
        v->play_drop_enqueue = 0;
        flush_capture_ring_locked(v);
    }
    xSemaphoreGive(v->lock);

    if (already_paused) {
        return true;
    }
    if (!can_pause) {
        if (!auto_pause && v->active) {
            stop_voice_session(v, true);
        }
        return false;
    }
    if (!ws_send_text(v, "{\"type\":\"standby\",\"active\":true}")) {
        ESP_LOGW(TAG, "Standby pause notify failed; closing voice");
        fail_voice_session(v, "Voice pause send failed", false);
        return false;
    }
    /* Tear down audio tasks/AFE and close ES8311/ES7210/I2S so Light Sleep runs unimpeded. */
    arc_audio_stop();
    xSemaphoreTake(v->lock, portMAX_DELAY);
    bool failed = voice_link_failed_locked(v, arc_now_ms(), true);
    xSemaphoreGive(v->lock);
    if (failed) {
        stop_voice_session(v, false);
        return false;
    }
    cancel_voice_start(v);
    arc_crash_mark("idle");
    arc_state_set_voice_paused(true);
    if (keep_error) {
        arc_state_set_voice(ARC_VOICE_ERROR, true, muted, pers, det[0] ? det : "Voice error");
    } else {
        arc_state_set_voice(ARC_VOICE_SLEEPING, true, muted, pers, "Standby · instant wake");
    }
    if (drop_ov || drop_st || drop_pl) {
        ESP_LOGW(TAG, "Voice drops before pause: cap_overflow=%lu cap_stale=%lu play_enqueue=%lu",
                 (unsigned long)drop_ov, (unsigned long)drop_st, (unsigned long)drop_pl);
    }
    ESP_LOGI(TAG, "Voice paused in warm standby (WSS kept open, audio stopped, err=%d)", (int)keep_error);
    return true;
}

static void resume_voice_session(voice_ctx_t *v)
{
    int64_t now = arc_now_ms();
    xSemaphoreTake(v->lock, portMAX_DELAY);
    /* Check capture credit before allowing the paused session to send audio again. */
    bool link_ok = !voice_link_failed_locked(v, now, true) && v->configured &&
                   esp_websocket_client_is_connected(v->client);
    if (!link_ok) {
        set_error_locked(v, "Warm voice link unavailable");
        xSemaphoreGive(v->lock);
        stop_voice_session(v, false);
        return;
    }
    bool was_muted = v->muted;
    uint32_t epoch = v->active_epoch;
    bool cap = v->capture_enabled;
    bool play = v->playback_enabled;
    char pers[32];
    strlcpy(pers, v->personality, sizeof(pers));
    v->standby_paused = false;
    v->muted = false;
    v->saw_speaking = false;
    v->pending_eco_standby = false;
    v->pending_start_listening = false;
    v->released_since_ms = (!cap && !play) ? now : 0;
    v->assistant_state = ARC_VOICE_WAKING;
    v->listening_since_ms = now;
    v->last_activity_ms = now;
    flush_capture_ring_locked(v);
    arc_state_set_voice_paused(false);
    arc_state_set_voice(ARC_VOICE_WAKING, true, false, pers, "Waking Jarvis...");
    xSemaphoreGive(v->lock);

    /* Signal server FIRST so the upstream voice model wakes (or auto-starts if lease ended) in parallel with local audio open. */
    bool ok = ws_send_text(v, "{\"type\":\"standby\",\"active\":false}");
    if (ok && was_muted) {
        ok = ws_send_text(v, "{\"type\":\"state\",\"muted\":false}");
    }
    if (ok && !cap && !play) {
        ok = ws_send_text(v, "{\"type\":\"start_listening\"}");
    }
    if (!ok) {
        ESP_LOGW(TAG, "Warm standby resume send failed; reconnecting voice");
        fail_voice_session(v, "Voice resume send failed", false);
        return;
    }

    char audio_err_msg[64] = {0};
    esp_err_t audio_err = arc_audio_start(on_audio_capture, on_audio_playback_ack, v,
                                          audio_err_msg, sizeof(audio_err_msg));
    if (audio_err != ESP_OK) {
        fail_voice_session(v, audio_err_msg[0] ? audio_err_msg : "Audio codec init failed", true);
        return;
    }
    arc_audio_reconfigure(epoch, cap, play);
    arc_audio_set_muted(false);
    arc_crash_mark("voice_live");
    ESP_LOGI(TAG, "Voice resumed from warm standby (epoch=%lu)", (unsigned long)epoch);
}

static bool process_pending_control_tx(voice_ctx_t *v)
{
    bool do_hello = false;
    bool hello_muted = false;
    bool do_pong = false;
    pending_config_t cfg = {0};
    bool do_ack = false;
    uint32_t ack_epoch = 0;
    uint32_t ack_frames = 0;

    xSemaphoreTake(v->lock, portMAX_DELAY);
    if (v->pending_hello) {
        v->pending_hello = false;
        do_hello = true;
        hello_muted = v->muted;
    }
    if (v->pending_pong) {
        v->pending_pong = false;
        do_pong = true;
    }
    if (v->pending_cfg.pending) {
        cfg = v->pending_cfg;
        v->pending_cfg.pending = false;
    }
    if (v->configured && v->playback_enabled && v->playback_acked > v->playback_ack_sent) {
        do_ack = true;
        ack_epoch = v->active_epoch;
        ack_frames = v->playback_acked;
    }
    xSemaphoreGive(v->lock);

    if (do_hello && !send_hello(v, hello_muted)) {
        return false;
    }
    if (do_pong && !ws_send_text(v, "{\"type\":\"pong\"}")) {
        return false;
    }
    if (cfg.pending) {
        ESP_LOGI(TAG, "Voice configure epoch=%lu cap=%d play=%d cw=%lu pw=%lu",
                 (unsigned long)cfg.epoch, (int)cfg.capture, (int)cfg.playback,
                 (unsigned long)cfg.cw, (unsigned long)cfg.pw);
        /* Apply audio barrier first (when audio is running), send configured, then open the new epoch for TX. */
        bool paused = false;
        xSemaphoreTake(v->lock, portMAX_DELAY);
        paused = v->standby_paused;
        xSemaphoreGive(v->lock);
        if (!paused) {
            arc_audio_reconfigure(cfg.epoch, cfg.capture, cfg.playback);
        }
        if (!send_configured(v, &cfg)) {
            ESP_LOGW(TAG, "Voice send_configured(epoch=%lu) failed", (unsigned long)cfg.epoch);
            return false;
        }
        xSemaphoreTake(v->lock, portMAX_DELAY);
        if (v->active && !v->pending_cfg.pending) {
            v->active_epoch = cfg.epoch;
            if (v->interrupted_epoch != cfg.epoch) {
                v->interrupted_epoch = 0;
                v->interrupt_drop_until_ms = 0;
            }
            v->capture_enabled = cfg.capture;
            v->playback_enabled = cfg.playback;
            if (!cfg.capture && !cfg.playback) {
                v->overtake_prep_latched = false;
                v->overtake_prep_until_ms = 0;
                if (v->released_since_ms == 0) {
                    v->released_since_ms = arc_now_ms();
                }
            } else {
                v->released_since_ms = 0;
                v->pending_start_listening = false;
            }
            v->capture_window = cfg.cw;
            v->capture_sent = 0;
            v->capture_acked = 0;
            v->playback_acked = 0;
            v->playback_ack_sent = 0;
            v->cap_window_full_since_ms = 0;
            flush_capture_ring_locked(v);
            v->configured = true;
        }
        xSemaphoreGive(v->lock);
    }
    if (do_ack) {
        if (!send_playback_ack(v, ack_epoch, ack_frames)) {
            return false;
        }
        xSemaphoreTake(v->lock, portMAX_DELAY);
        if (v->active_epoch == ack_epoch && ack_frames > v->playback_ack_sent) {
            v->playback_ack_sent = ack_frames;
        }
        xSemaphoreGive(v->lock);
    }
    return true;
}

static bool drain_capture_frames(voice_ctx_t *v)
{
    for (unsigned sent_in_pass = 0; sent_in_pass < MAX_CAPTURE_BURST_PER_PASS; ++sent_in_pass) {
        bool have = false;
        xSemaphoreTake(v->lock, portMAX_DELAY);
        while (v->cap_count > 0) {
            const capture_slot_t *front = &v->cap_ring[v->cap_head];
            if (!v->configured || !v->capture_enabled || front->epoch != v->active_epoch) {
                pop_capture_front_locked(v);
                continue;
            }
            if ((arc_now_ms() - front->created_ms) > CAPTURE_STALE_MS) {
                pop_capture_front_locked(v);
                v->cap_drop_stale++;
                continue;
            }
            if ((v->capture_sent - v->capture_acked) >= v->capture_window) {
                break;
            }
            v->tx_scratch = *front;
            pop_capture_front_locked(v);
            /* Reserve the sequence slot BEFORE ws_send_bin so a fast capture ACK from arc_ws
             * (prio 6) can never arrive before capture_sent increments and get dropped. */
            v->capture_sent++;
            if (v->capture_sent - v->capture_acked == v->capture_window) {
                v->cap_window_full_since_ms = arc_now_ms();
            }
            have = true;
            break;
        }
        xSemaphoreGive(v->lock);

        if (!have) {
            return true;
        }
        if (!ws_send_bin(v, v->tx_scratch.pcm, ARC_VOICE_FRAME_BYTES)) {
            ESP_LOGW(TAG, "Voice capture ws_send_bin failed (epoch=%lu)", (unsigned long)v->tx_scratch.epoch);
            return false;
        }
        arc_state_record_voice_tx();
    }

    /* Yield back to process_pending_control_tx() so playback_ack interleaves, then resume immediately. */
    bool more_sendable = false;
    xSemaphoreTake(v->lock, portMAX_DELAY);
    if (v->configured && v->capture_enabled && v->cap_count > 0 &&
        (v->capture_sent - v->capture_acked) < v->capture_window) {
        more_sendable = true;
    }
    xSemaphoreGive(v->lock);
    if (more_sendable) {
        wake_voice_task(v);
    }
    return true;
}

static void toggle_voice_mute(voice_ctx_t *v)
{
    xSemaphoreTake(v->lock, portMAX_DELAY);
    v->muted = !v->muted;
    bool muted = v->muted;
    v->last_activity_ms = arc_now_ms();
    if (muted) {
        v->assistant_turn = ARC_VOICE_TURN_IDLE;
        zero_queued_capture_locked(v);
    }
    arc_state_set_voice_muted(muted);
    xSemaphoreGive(v->lock);
    if (v->active) {
        arc_audio_set_muted(muted);
        (void)ws_send_text(v, muted ? "{\"type\":\"state\",\"muted\":true}"
                                    : "{\"type\":\"state\",\"muted\":false}");
    }
}

static void voice_task(void *arg)
{
    voice_ctx_t *v = (voice_ctx_t *)arg;
    for (;;) {
        arc_voice_cmd_t cmd = arc_action_consume_voice_cmd();
        switch (cmd) {
        case ARC_VOICE_CMD_STOP:
        case ARC_VOICE_CMD_PAUSE:
            if (v->active) {
                cancel_voice_start(v);
                if (cmd == ARC_VOICE_CMD_STOP) {
                    stop_voice_session(v, true);
                } else if (!v->standby_paused) {
                    (void)pause_voice_session(v, false);
                }
            } else if (v->want_voice) {
                cancel_voice_start(v);
                arc_state_set_voice(ARC_VOICE_OFF, false, v->muted, DEFAULT_PERSONALITY, "Tap Voice or BOOT");
            }
            break;
        case ARC_VOICE_CMD_START:
            if (arc_state_is_standby()) {
                break;
            }
            if (!v->active) {
                if (!v->want_voice) {
                    v->muted = false;
                }
                request_voice_start(v);
            } else if (v->standby_paused) {
                request_voice_start(v);
                resume_voice_session(v);
            } else {
                request_voice_listening(v);
            }
            break;
        case ARC_VOICE_CMD_NONE:
        default:
            break;
        }

        if (!v->active) {
            if (arc_action_consume_voice_mute_toggle() && v->want_voice) {
                toggle_voice_mute(v);
            }
            (void)arc_action_consume_voice_start_listening();
            (void)arc_action_consume_voice_interrupt();
            TickType_t wait = service_voice_start(v);
            if (wait != 0) {
                (void)ulTaskNotifyTake(pdTRUE, wait);
            }
            continue;
        }

        if (v->standby_paused) {
            (void)arc_action_consume_voice_mute_toggle();
            (void)arc_action_consume_voice_start_listening();
            (void)arc_action_consume_voice_interrupt();
            xSemaphoreTake(v->lock, portMAX_DELAY);
            bool failed = voice_link_failed_locked(v, arc_now_ms(), false);
            xSemaphoreGive(v->lock);
            if (failed) {
                stop_voice_session(v, false);
                continue;
            }
            if (!process_pending_control_tx(v)) {
                fail_voice_session(v, "Voice send failed", false);
                continue;
            }
            /* Stay asleep until server 10 s ping or BOOT wake notifies voice_task. */
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10000));
            continue;
        }

        if (arc_action_consume_voice_start_listening()) {
            request_voice_listening(v);
        }

        bool auto_standby = false;
        const char *auto_standby_reason = "idle";
        bool saw_speaking_snap = false;
        bool overtake_busy = arc_state_is_overtake_active();
        bool usb_awake = arc_power_auto_sleep_inhibited();
        xSemaphoreTake(v->lock, portMAX_DELAY);
        int64_t now = arc_now_ms();
        if (voice_link_failed_locked(v, now, !v->standby_paused)) {
            xSemaphoreGive(v->lock);
            stop_voice_session(v, false);
            continue;
        }
        bool has_audio_lease = voice_has_audio_lease_locked(v);
        if (arc_voice_start_expired(v->voice_start_until_ms, now, has_audio_lease)) {
            set_error_locked(v, VOICE_START_TIMEOUT);
            xSemaphoreGive(v->lock);
            cancel_voice_start(v);
            stop_voice_session(v, false);
            continue;
        }
        if (has_audio_lease) {
            v->voice_start_until_ms = 0;
            if (v->lease_ready_at_ms == 0) {
                v->lease_ready_at_ms = now;
            } else if (now - v->lease_ready_at_ms >= VOICE_RETRY_RESET_MS) {
                v->wss_retries = 0;
            }
        } else {
            v->lease_ready_at_ms = 0;
        }
        bool overtake_preparing = v->overtake_prep_latched && now < v->overtake_prep_until_ms;
        bool listening_live = v->configured && v->capture_enabled &&
                              v->assistant_state == ARC_VOICE_LISTENING && !v->muted;
        bool released_grace = v->configured && !has_audio_lease;
        if (overtake_busy) {
            v->last_activity_ms = now;
            v->pending_eco_standby = false;
            if (released_grace && v->released_since_ms > 0) {
                v->released_since_ms = now;
            }
        } else {
            if (listening_live) {
                if (usb_awake || arc_voice_turn_delays_standby(v->assistant_turn, v->turn_started_ms, now)) {
                    v->last_activity_ms = now;
                } else {
                    arc_voice_levels_t lvl;
                    arc_state_get_voice_levels(&lvl);
                    if (lvl.mic_rms >= VOICE_SPEECH_RMS_THRESHOLD || lvl.spk_rms > 0) {
                        v->last_activity_ms = now;
                    }
                }
            }
            if (overtake_preparing) {
                /* Keep live Voice awake during bounded overtake preparation without resetting
                 * last_activity_ms on silence (so expiry auto-pauses immediately unless speech occurred). */
                v->pending_eco_standby = false;
            } else if (v->voice_start_until_ms != 0 || v->pending_cfg.pending || v->pending_start_listening) {
                /* Let Voice acquire the requested lease before considering auto-standby. */
            } else if (released_grace) {
                if (v->released_since_ms == 0) {
                    v->released_since_ms = now;
                } else if ((now - v->released_since_ms) >= VOICE_RELEASED_STANDBY_MS) {
                    auto_standby = true;
                    auto_standby_reason = "released";
                }
            } else if (v->pending_eco_standby ||
                       (v->configured && v->assistant_state == ARC_VOICE_SLEEPING)) {
                /* The second test catches an eco sleep whose pending flag overtake cleared above. */
                auto_standby = true;
                auto_standby_reason = "eco_sleep";
            } else if (listening_live && !usb_awake &&
                       arc_voice_listening_idle(v->last_activity_ms, v->listening_since_ms, now, v->saw_speaking)) {
                auto_standby = true;
                saw_speaking_snap = v->saw_speaking;
            }
        }
        xSemaphoreGive(v->lock);

        if (auto_standby) {
            /* On USB/charger power, pause Voice (warm WSS) but keep the badge awake. */
            bool inhibit_sleep = usb_awake;
            ESP_LOGI(TAG, "Auto-standby (%s, replied=%d, usb_awake=%d); pausing voice (warm WSS)",
                     auto_standby_reason, (int)saw_speaking_snap, (int)inhibit_sleep);
            if (pause_voice_session(v, true) && !inhibit_sleep) {
                arc_power_request_standby();
            }
            continue;
        }

        if (!process_pending_control_tx(v)) {
            fail_voice_session(v, "Voice send failed", false);
            continue;
        }

        /* Evaluate initial auto-start and explicit reclaim AFTER pending configure barriers commit. */
        bool do_start_listening = false;
        bool unmute_for_start = false;
        xSemaphoreTake(v->lock, portMAX_DELAY);
        if (v->ready && v->active_epoch == 0 && !v->configured && !v->pending_cfg.pending &&
            !v->auto_start_sent && (arc_now_ms() - v->ready_at_ms) >= AUTO_START_DELAY_MS) {
            v->auto_start_sent = true;
            do_start_listening = true;
        }
        if (v->pending_start_listening && v->ready && !v->pending_cfg.pending) {
            v->pending_start_listening = false;
            if (!voice_has_audio_lease_locked(v)) {
                int64_t retry_now = arc_now_ms();
                v->auto_start_sent = true;
                do_start_listening = true;
                unmute_for_start = v->muted;
                v->muted = false;
                if (unmute_for_start) {
                    arc_state_set_voice_muted(false);
                }
                v->saw_speaking = false;
                v->pending_eco_standby = false;
                v->released_since_ms = retry_now;
                v->listening_since_ms = retry_now;
                v->last_activity_ms = retry_now;
            }
        }
        xSemaphoreGive(v->lock);

        if (do_start_listening) {
            bool ok = true;
            if (unmute_for_start) {
                arc_audio_set_muted(false);
                ok = ws_send_text(v, "{\"type\":\"state\",\"muted\":false}");
            }
            if (ok) {
                ok = ws_send_text(v, "{\"type\":\"start_listening\"}");
            }
            if (!ok) {
                ESP_LOGW(TAG, "Voice start_listening send failed");
                fail_voice_session(v, "Voice start send failed", false);
                continue;
            }
            ESP_LOGI(TAG, "Voice requested start_listening over existing WSS");
        }

        if (arc_action_consume_voice_interrupt()) {
            bool can_send = false;
            xSemaphoreTake(v->lock, portMAX_DELAY);
            if (v->active && !v->standby_paused && v->configured) {
                int64_t now_ms = arc_now_ms();
                v->interrupted_epoch = v->active_epoch;
                v->interrupt_drop_until_ms = now_ms + VOICE_INTERRUPT_DROP_MS;
                v->last_activity_ms = now_ms;
                can_send = true;
            }
            xSemaphoreGive(v->lock);
            arc_audio_clear_playback();
            if (can_send) {
                if (!ws_send_text(v, "{\"type\":\"interrupt\"}")) {
                    ESP_LOGW(TAG, "Voice interrupt send failed");
                    fail_voice_session(v, "Voice interrupt send failed", false);
                    continue;
                }
                ESP_LOGI(TAG, "Voice interrupted playback via BOOT button");
            }
        }

        if (arc_action_consume_voice_mute_toggle()) {
            toggle_voice_mute(v);
        }

        if (!drain_capture_frames(v)) {
            fail_voice_session(v, "Voice audio send failed", false);
            continue;
        }

        (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(15));
    }
}

static void destroy_voice_ctx(voice_ctx_t *v)
{
    if (!v) {
        return;
    }
    free(v->rx_buf);
    free(v->cap_ring);
    if (v->lock) {
        vSemaphoreDelete(v->lock);
    }
    explicit_bzero(v, sizeof(*v));
    free(v);
}

esp_err_t arc_voice_start(const arc_provisioning_t *provisioning)
{
    if (!provisioning) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_voice) {
        return ESP_OK;
    }
    voice_ctx_t *v = (voice_ctx_t *)arc_calloc_psram_or_ram(sizeof(*v));
    if (!v) {
        return ESP_ERR_NO_MEM;
    }
    v->prov = provisioning;
    v->lock = xSemaphoreCreateMutex();
    v->cap_ring = (capture_slot_t *)arc_calloc_psram_or_ram(CAPTURE_BACKLOG_SLOTS * sizeof(capture_slot_t));
    v->rx_buf = (uint8_t *)arc_calloc_psram_or_ram(RX_BUFFER_SIZE);
    if (!v->lock || !v->cap_ring || !v->rx_buf) {
        destroy_voice_ctx(v);
        return ESP_ERR_NO_MEM;
    }

    s_voice = v;
    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(voice_task, "arc_voice", VOICE_TASK_STACK, v,
                                                    VOICE_TASK_PRIORITY, &v->task_handle,
                                                    tskNO_AFFINITY, VOICE_TASK_CAPS);
    if (ok != pdPASS) {
        s_voice = NULL;
        destroy_voice_ctx(v);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
