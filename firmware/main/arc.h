#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "arc_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ARC_VOICE_CERT_PEM_MAX 2048
/* How long POST /overtake keeps USB attached and clocked in Connected Standby. */
#define OVERTAKE_USB_DEFAULT_WINDOW_MS 90000U
/* TinyUSB and Overtake must share this core, with Overtake at lower priority, to
 * avoid the CDC OUT staging-buffer DMA reuse race. Core 0 avoids contention
 * with the ESP-SR AFE's 64 ms processing cadence on Core 1. */
#define ARC_USB_TASK_CORE 0

typedef struct {
    bool mounted;
    bool suspended;
    bool ready;
    bool soft_disconnected;
} arc_usb_status_t;

typedef struct {
    uint32_t empty_polls;
    int64_t max_empty_us; /* Longest interval from an empty poll until bytes were read. */
} arc_usb_read_stats_t;

typedef struct {
    char wifi_ssid[33];
    char wifi_pass[65];
    char wg_private[ARC_KEY_LEN];
    char wg_peer[ARC_KEY_LEN];
    char wg_psk[ARC_KEY_LEN];
    char wg_ip[16];
    char wg_mask[16];
    char wg_endpoint[48];
    uint16_t wg_port;
    char control_host[64];
    uint16_t control_port;
    char overtake_token[ARC_TOKEN_LEN];

    /* Optional Phase 2 voice bridge (/phone/v1) credentials. */
    bool voice_configured;
    char voice_host[64];
    uint16_t voice_port;
    char voice_token[ARC_TOKEN_LEN];
    char voice_cert_sha256[65];
    char voice_cert_pem[ARC_VOICE_CERT_PEM_MAX];
} arc_provisioning_t;

esp_err_t arc_provisioning_load(arc_provisioning_t *out);

esp_err_t arc_tunnel_connect(const arc_provisioning_t *provisioning);
void arc_tunnel_disconnect(void);
esp_err_t arc_tunnel_restore_route(void);
bool arc_tunnel_is_up(void);
void arc_tunnel_poll_state(void);

esp_err_t arc_usb_start(void);
/* Configured and not soft-disconnected; stays true across a host suspend (mid-session checks). */
bool arc_usb_mounted(void);
/* Configured, not suspended, and not soft-disconnected (the host can talk to us right now). */
bool arc_usb_ready(void);
bool arc_usb_is_soft_disconnected(void);
void arc_usb_soft_disconnect(void);
void arc_usb_soft_connect(void);
/* Pulses a 60 ms detach/attach only when the link is not ready; never disrupts a working link. */
void arc_usb_soft_reattach(void);
void arc_usb_get_status(arc_usb_status_t *out);
esp_err_t arc_usb_launch_helper(const char *nonce, char *stage_out, size_t stage_size,
                                char *error_out, size_t error_size);
esp_err_t arc_usb_read_helper_hello(char *out, size_t out_size, uint32_t timeout_ms,
                                    char *stage_out, size_t stage_size,
                                    char *error_out, size_t error_size);
esp_err_t arc_usb_read_frame_length(uint32_t *length, uint32_t timeout_ms);
esp_err_t arc_usb_read_exact(void *buffer, size_t length, uint32_t timeout_ms);
/* Accumulates stats across reads when stats is non-NULL. */
esp_err_t arc_usb_read_exact_with_stats(void *buffer, size_t length, uint32_t timeout_ms,
                                       arc_usb_read_stats_t *stats);
esp_err_t arc_usb_write_frame(const void *payload, size_t length);
void arc_usb_end_helper(void);

esp_err_t arc_overtake_start(const char *node, const arc_provisioning_t *provisioning);
void arc_overtake_notify(void);
esp_err_t arc_voice_start(const arc_provisioning_t *provisioning);
void arc_voice_notify(void);
/* Untouched arc_ws stack bytes in the current (or last) voice session; 0 before its first WS event. */
uint32_t arc_voice_ws_stack_hwm(void);

esp_err_t arc_ui_start(void);
esp_err_t arc_ui_init(void);
bool arc_ui_is_sleeping(void);
void arc_ui_enter_standby(void);
void arc_ui_exit_standby(void);
typedef struct {
    int32_t lvgl_core;
    uint32_t refresh_ms_x10;
    uint32_t flush_wait_ms_x10;
} arc_ui_display_stats_t;
void arc_ui_get_display_stats(arc_ui_display_stats_t *out);

void arc_power_request_standby(void);
void arc_power_request_wake(bool start_voice);
void arc_power_wake_sync(bool start_voice);
/* Safe from TinyUSB callbacks: only asks telemetry_task to re-evaluate the USB power policy. */
void arc_power_notify_usb_event(void);
void arc_power_request_overtake_usb_window(void);
bool arc_power_is_usb_held(void);
/* True on USB or charger power: suppresses HUD auto-dim/sleep and standby on Voice auto-pause.
 * Manual standby (BOOT long-press, HUD SLEEP, POST /standby) is unaffected. */
bool arc_power_auto_sleep_inhibited(void);
/* Seconds since the last good BQ27220 read, or -1 before the first one. */
int32_t arc_power_batt_age_s(void);
bool arc_network_wifi_is_connected(void);
void arc_network_wake_wifi_retry(void);

#ifdef __cplusplus
}
#endif
