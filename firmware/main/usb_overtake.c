#include "arc.h"
#include "arc_state.h"
#include "arc_util.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "class/cdc/cdc_device.h"
#include "class/hid/hid_device.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/sha256.h"
#include "tinyusb.h"
#include "tinyusb_cdc_acm.h"
#include "tinyusb_default_config.h"

#define USB_HOST_WAIT_MS 120000U
#define USB_REATTACH_PULSE_MS 500U
#define HID_READY_TIMEOUT_MS 250U
#define HID_REPORT_DELAY_MS 5U
#define SERIAL_READY_POLL_MS 1000U
#define SERIAL_ACK_DRAIN_QUIET_MS 100U
#define HELPER_STAGE_TIMEOUT_MS 15000U
#define CDC_IO_TIMEOUT_MS 40000U
#define CDC_END_TIMEOUT_MS 2000U

static const uint32_t RUN_DIALOG_DELAYS_MS[] = {1500U, 5000U, 10000U};
static const uint32_t RUN_ATTEMPT_WAITS_MS[] = {30000U, 50000U, 55000U};
#define RUN_ATTEMPTS (sizeof(RUN_DIALOG_DELAYS_MS) / sizeof(RUN_DIALOG_DELAYS_MS[0]))

enum {
    ITF_NUM_CDC = 0,
    ITF_NUM_CDC_DATA,
    ITF_NUM_HID,
    ITF_NUM_TOTAL,
};

enum {
    STRID_LANGID = 0,
    STRID_MANUFACTURER,
    STRID_PRODUCT,
    STRID_SERIAL,
    STRID_CDC_INTERFACE,
    STRID_HID_INTERFACE,
};

enum {
    EPNUM_CDC_NOTIF = 1,
    EPNUM_CDC_DATA,
    EPNUM_HID,
};

#define USB_DESC_TOTAL_LEN (TUD_CONFIG_DESC_LEN + TUD_CDC_DESC_LEN + TUD_HID_DESC_LEN)

extern const uint8_t overtake_helper_ps1_start[] asm("_binary_overtake_helper_ps1_start");
extern const uint8_t overtake_helper_ps1_end[] asm("_binary_overtake_helper_ps1_end");

static const char *TAG = "usb";
static atomic_bool s_soft_disconnected;

static const uint8_t s_hid_report_descriptor[] = {
    TUD_HID_REPORT_DESC_KEYBOARD(HID_REPORT_ID(HID_ITF_PROTOCOL_KEYBOARD)),
};
static const uint8_t s_ascii_keycodes[128][2] = {HID_ASCII_TO_KEYCODE};

static const char *s_usb_strings[] = {
    (char[]){0x09, 0x04},
    "Jarvis Arc",
    "Jarvis Arc",
    "JARVIS-ARC",
    "Overtake serial transport",
    "Overtake keyboard",
};

static const uint8_t s_usb_configuration_descriptor[] = {
    TUD_CONFIG_DESCRIPTOR(1, ITF_NUM_TOTAL, 0, USB_DESC_TOTAL_LEN,
                          TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 500),
    TUD_CDC_DESCRIPTOR(ITF_NUM_CDC, STRID_CDC_INTERFACE,
                       0x80 | EPNUM_CDC_NOTIF, 8,
                       EPNUM_CDC_DATA, 0x80 | EPNUM_CDC_DATA, 64),
    TUD_HID_DESCRIPTOR(ITF_NUM_HID, STRID_HID_INTERFACE, false,
                       sizeof(s_hid_report_descriptor), 0x80 | EPNUM_HID, 16, 1),
};

uint8_t const *tud_hid_descriptor_report_cb(uint8_t instance)
{
    (void)instance;
    return s_hid_report_descriptor;
}

uint16_t tud_hid_get_report_cb(uint8_t instance, uint8_t report_id,
                               hid_report_type_t report_type, uint8_t *buffer,
                               uint16_t requested_length)
{
    (void)instance;
    (void)report_id;
    (void)report_type;
    (void)buffer;
    (void)requested_length;
    return 0;
}

void tud_hid_set_report_cb(uint8_t instance, uint8_t report_id,
                           hid_report_type_t report_type,
                           uint8_t const *buffer, uint16_t size)
{
    (void)instance;
    (void)report_id;
    (void)report_type;
    (void)buffer;
    (void)size;
}

static void set_failure(char *stage_out, size_t stage_size, const char *stage,
                        char *error_out, size_t error_size, const char *message)
{
    if (stage_out && stage_size > 0) {
        strlcpy(stage_out, stage ? stage : "unknown", stage_size);
    }
    if (error_out && error_size > 0) {
        strlcpy(error_out, message ? message : "", error_size);
    }
}

static bool usb_interrupted(char *stage_out, size_t stage_size, char *error_out, size_t error_size)
{
    if (arc_action_overtake_abort_pending()) {
        set_failure(stage_out, stage_size, "aborted", error_out, error_size, "Aborted by user");
        return true;
    }
    if (!arc_usb_mounted()) {
        set_failure(stage_out, stage_size, "usb_host", error_out, error_size, "USB host disconnected");
        return true;
    }
    return false;
}

static bool interruptible_delay_ms(uint32_t delay_ms, char *stage_out, size_t stage_size,
                                   char *error_out, size_t error_size)
{
    int64_t deadline = arc_now_ms() + (int64_t)delay_ms;
    while (arc_now_ms() < deadline) {
        if (usb_interrupted(stage_out, stage_size, error_out, error_size)) {
            return false;
        }
        int64_t remaining = deadline - arc_now_ms();
        uint32_t step = remaining > 50 ? 50U : (uint32_t)(remaining > 0 ? remaining : 1);
        vTaskDelay(pdMS_TO_TICKS(step));
    }
    return !usb_interrupted(stage_out, stage_size, error_out, error_size);
}

static bool ascii_key(char character, uint8_t *modifier, uint8_t *key)
{
    unsigned char code = (unsigned char)character;
    if (code >= sizeof(s_ascii_keycodes) / sizeof(s_ascii_keycodes[0]) ||
        s_ascii_keycodes[code][1] == 0) {
        return false;
    }
    *modifier = s_ascii_keycodes[code][0] ? KEYBOARD_MODIFIER_LEFTSHIFT : 0;
    *key = s_ascii_keycodes[code][1];
    return true;
}

static bool wait_hid_ready(uint32_t timeout_ms)
{
    int64_t deadline = arc_now_ms() + (int64_t)timeout_ms;
    while (arc_now_ms() < deadline) {
        if (arc_action_overtake_abort_pending()) {
            return false;
        }
        if (arc_usb_mounted() && tud_hid_ready()) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return false;
}

static esp_err_t hid_report(uint8_t modifier, uint8_t key)
{
    uint8_t keys[6] = {key};
    if (!wait_hid_ready(HID_READY_TIMEOUT_MS)) {
        return ESP_ERR_TIMEOUT;
    }
    if (!tud_hid_keyboard_report(HID_ITF_PROTOCOL_KEYBOARD, modifier, key ? keys : NULL)) {
        return ESP_FAIL;
    }
    vTaskDelay(pdMS_TO_TICKS(HID_REPORT_DELAY_MS));
    if (!wait_hid_ready(HID_READY_TIMEOUT_MS)) {
        return ESP_ERR_TIMEOUT;
    }
    if (!tud_hid_keyboard_report(HID_ITF_PROTOCOL_KEYBOARD, 0, NULL)) {
        return ESP_FAIL;
    }
    vTaskDelay(pdMS_TO_TICKS(HID_REPORT_DELAY_MS));
    return ESP_OK;
}

static esp_err_t hid_type(const char *text)
{
    for (; *text; ++text) {
        if (arc_action_overtake_abort_pending() || !arc_usb_mounted()) {
            return ESP_ERR_INVALID_STATE;
        }
        uint8_t modifier = 0;
        uint8_t key = 0;
        if (!ascii_key(*text, &modifier, &key)) {
            return ESP_ERR_INVALID_ARG;
        }
        esp_err_t err = hid_report(modifier, key);
        if (err != ESP_OK) {
            return err;
        }
    }
    return ESP_OK;
}

static void drain_cdc_rx(void)
{
    uint8_t discard[128];
    for (;;) {
        size_t received = 0;
        if (tinyusb_cdcacm_read(TINYUSB_CDC_ACM_0, discard, sizeof(discard), &received) != ESP_OK ||
            received == 0) {
            break;
        }
    }
}

static void flush_cdc_buffers(void)
{
    tud_cdc_n_write_clear(TINYUSB_CDC_ACM_0);
    tud_cdc_n_read_flush(TINYUSB_CDC_ACM_0);
    drain_cdc_rx();
}

static void drain_serial_quiet(uint32_t quiet_ms)
{
    uint8_t discard[128];
    int64_t deadline = arc_now_ms() + (int64_t)quiet_ms;
    while (arc_now_ms() < deadline) {
        if (!arc_usb_mounted() || arc_action_overtake_abort_pending()) {
            return;
        }
        size_t received = 0;
        if (tinyusb_cdcacm_read(TINYUSB_CDC_ACM_0, discard, sizeof(discard), &received) == ESP_OK &&
            received > 0) {
            deadline = arc_now_ms() + (int64_t)quiet_ms;
        } else {
            vTaskDelay(pdMS_TO_TICKS(5));
        }
    }
}

static esp_err_t cdc_write_all_timeout(const void *data, size_t length, uint32_t timeout_ms, bool ignore_abort)
{
    const uint8_t *cursor = (const uint8_t *)data;
    int64_t deadline = arc_now_ms() + (int64_t)timeout_ms;
    while (length > 0 && arc_now_ms() < deadline) {
        if ((!ignore_abort && arc_action_overtake_abort_pending()) || !arc_usb_mounted()) {
            return ESP_ERR_INVALID_STATE;
        }
        size_t queued = tinyusb_cdcacm_write_queue(TINYUSB_CDC_ACM_0, cursor, length);
        if (queued > 0) {
            cursor += queued;
            length -= queued;
        }
        esp_err_t flushed = tinyusb_cdcacm_write_flush(TINYUSB_CDC_ACM_0, pdMS_TO_TICKS(50));
        if (flushed != ESP_OK && flushed != ESP_ERR_TIMEOUT && flushed != ESP_ERR_NOT_FINISHED) {
            return flushed;
        }
        if (queued == 0) {
            vTaskDelay(pdMS_TO_TICKS(2));
        }
    }
    if (length > 0) {
        return ESP_ERR_TIMEOUT;
    }
    /* Wait for the final queued bytes to leave the TX FIFO within the remaining budget. */
    while (arc_now_ms() < deadline) {
        if ((!ignore_abort && arc_action_overtake_abort_pending()) || !arc_usb_mounted()) {
            return ESP_ERR_INVALID_STATE;
        }
        esp_err_t flushed = tinyusb_cdcacm_write_flush(TINYUSB_CDC_ACM_0, pdMS_TO_TICKS(50));
        if (flushed == ESP_OK) {
            return ESP_OK;
        }
        if (flushed != ESP_ERR_TIMEOUT && flushed != ESP_ERR_NOT_FINISHED) {
            return flushed;
        }
    }
    return ESP_ERR_TIMEOUT;
}

esp_err_t arc_usb_read_exact_with_stats(void *buffer, size_t length, uint32_t timeout_ms,
                                       arc_usb_read_stats_t *stats)
{
    uint8_t *cursor = (uint8_t *)buffer;
    int64_t deadline = arc_now_ms() + (int64_t)timeout_ms;
    int64_t empty_since_us = -1;
    while (length > 0 && arc_now_ms() < deadline) {
        if (arc_action_overtake_abort_pending() || !arc_usb_mounted()) {
            return ESP_ERR_INVALID_STATE;
        }
        size_t received = 0;
        esp_err_t err = tinyusb_cdcacm_read(TINYUSB_CDC_ACM_0, cursor, length, &received);
        if (err != ESP_OK) {
            return err;
        }
        if (received > 0) {
            if (stats && empty_since_us >= 0) {
                int64_t empty_us = esp_timer_get_time() - empty_since_us;
                if (empty_us > stats->max_empty_us) {
                    stats->max_empty_us = empty_us;
                }
                empty_since_us = -1;
            }
            cursor += received;
            length -= received;
        } else {
            if (stats) {
                ++stats->empty_polls;
                if (empty_since_us < 0) {
                    empty_since_us = esp_timer_get_time();
                }
            }
            vTaskDelay(pdMS_TO_TICKS(2));
        }
    }
    return length == 0 ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t arc_usb_read_exact(void *buffer, size_t length, uint32_t timeout_ms)
{
    return arc_usb_read_exact_with_stats(buffer, length, timeout_ms, NULL);
}

esp_err_t arc_usb_read_frame_length(uint32_t *length, uint32_t timeout_ms)
{
    uint8_t raw[4];
    ESP_RETURN_ON_ERROR(arc_usb_read_exact(raw, sizeof(raw), timeout_ms), TAG, "frame header failed");
    *length = arc_decode_u32_le(raw);
    return ESP_OK;
}

esp_err_t arc_usb_write_frame(const void *payload, size_t length)
{
    if (!payload || length == 0 || length > ARC_HELPER_RESULT_LIMIT) {
        return ESP_ERR_INVALID_SIZE;
    }
    uint8_t raw[4];
    arc_encode_u32_le(raw, (uint32_t)length);
    ESP_RETURN_ON_ERROR(cdc_write_all_timeout(raw, sizeof(raw), CDC_IO_TIMEOUT_MS, false), TAG, "frame header write failed");
    return cdc_write_all_timeout(payload, length, CDC_IO_TIMEOUT_MS, false);
}

static esp_err_t read_windows_helper_error(uint32_t timeout_ms, char *stage_out, size_t stage_size,
                                           char *error_out, size_t error_size)
{
    uint8_t len_raw[2];
    if (arc_usb_read_exact(len_raw, sizeof(len_raw), timeout_ms) != ESP_OK) {
        set_failure(stage_out, stage_size, "helper_start", error_out, error_size,
                    "Incomplete Windows helper error length");
        return ESP_ERR_INVALID_RESPONSE;
    }
    uint16_t err_len = arc_decode_u16_le(len_raw);
    if (err_len > ARC_HELPER_ERROR_MAX) {
        set_failure(stage_out, stage_size, "helper_start", error_out, error_size,
                    "Windows helper error length exceeded limit");
        return ESP_ERR_INVALID_RESPONSE;
    }
    uint8_t msg_raw[ARC_HELPER_ERROR_MAX];
    if (err_len > 0 && arc_usb_read_exact(msg_raw, err_len, timeout_ms) != ESP_OK) {
        set_failure(stage_out, stage_size, "helper_start", error_out, error_size,
                    "Incomplete Windows helper error payload");
        return ESP_ERR_INVALID_RESPONSE;
    }
    char clean[88];
    arc_sanitize_text(clean, sizeof(clean), msg_raw, err_len);
    char formatted[96];
    snprintf(formatted, sizeof(formatted), "Win: %s", clean[0] ? clean : "helper exception");
    set_failure(stage_out, stage_size, "helper_start", error_out, error_size, formatted);
    ESP_LOGW(TAG, "Windows helper error: %s", formatted);
    return ESP_FAIL;
}

static esp_err_t expect_helper_marker(uint8_t expected, uint32_t timeout_ms,
                                      char *stage_out, size_t stage_size,
                                      char *error_out, size_t error_size)
{
    uint8_t marker = 0;
    esp_err_t err = arc_usb_read_exact(&marker, 1, timeout_ms);
    if (err != ESP_OK) {
        if (usb_interrupted(stage_out, stage_size, error_out, error_size)) {
            return err;
        }
        set_failure(stage_out, stage_size, "serial_read", error_out, error_size,
                    "USB serial read timed out awaiting helper ACK");
        return err;
    }
    if (marker == (uint8_t)'E') {
        uint8_t rest[3];
        if (arc_usb_read_exact(rest, sizeof(rest), timeout_ms) != ESP_OK) {
            set_failure(stage_out, stage_size, "helper_stage", error_out, error_size,
                        "Truncated error marker from PowerShell");
            return ESP_ERR_INVALID_RESPONSE;
        }
        uint8_t full[4] = {marker, rest[0], rest[1], rest[2]};
        if (!arc_is_error_magic(full)) {
            set_failure(stage_out, stage_size, "helper_stage", error_out, error_size,
                        "Invalid helper marker from PowerShell");
            return ESP_ERR_INVALID_RESPONSE;
        }
        return read_windows_helper_error(timeout_ms, stage_out, stage_size, error_out, error_size);
    }
    if (marker != expected) {
        set_failure(stage_out, stage_size, "helper_stage", error_out, error_size,
                    "Unexpected helper ACK marker");
        return ESP_ERR_INVALID_RESPONSE;
    }
    return ESP_OK;
}

static esp_err_t wait_for_helper_ready(uint32_t timeout_ms, char *stage_out, size_t stage_size,
                                       char *error_out, size_t error_size)
{
    int64_t deadline = arc_now_ms() + (int64_t)timeout_ms;
    while (arc_now_ms() < deadline) {
        if (usb_interrupted(stage_out, stage_size, error_out, error_size)) {
            return ESP_ERR_INVALID_STATE;
        }
        int64_t remaining = deadline - arc_now_ms();
        uint32_t poll_ms = remaining < (int64_t)SERIAL_READY_POLL_MS ? (uint32_t)remaining : SERIAL_READY_POLL_MS;
        if (poll_ms == 0) {
            break;
        }
        /* Clear any stale unconsumed probe before sending a fresh P\n. */
        tud_cdc_n_write_clear(TINYUSB_CDC_ACM_0);
        esp_err_t err = cdc_write_all_timeout(ARC_READY_PROBE, sizeof(ARC_READY_PROBE) - 1, poll_ms, false);
        if (err != ESP_OK) {
            if (usb_interrupted(stage_out, stage_size, error_out, error_size)) {
                return err;
            }
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        remaining = deadline - arc_now_ms();
        if (remaining <= 0) {
            break;
        }
        poll_ms = remaining < (int64_t)SERIAL_READY_POLL_MS ? (uint32_t)remaining : SERIAL_READY_POLL_MS;
        uint8_t ready = 0;
        err = arc_usb_read_exact(&ready, 1, poll_ms);
        if (err == ESP_ERR_TIMEOUT) {
            continue;
        }
        if (err != ESP_OK) {
            if (usb_interrupted(stage_out, stage_size, error_out, error_size)) {
                return err;
            }
            continue;
        }
        if (ready != (uint8_t)ARC_READY_ACK) {
            set_failure(stage_out, stage_size, "helper_stage", error_out, error_size,
                        "PowerShell rejected readiness probe");
            return ESP_ERR_INVALID_RESPONSE;
        }
        ESP_LOGI(TAG, "Windows serial probe acknowledged");
        return ESP_OK;
    }
    set_failure(stage_out, stage_size, "powershell_ready", error_out, error_size,
                "Windows did not open Overtake COM port");
    return ESP_ERR_TIMEOUT;
}

static esp_err_t transfer_helper(const char *nonce, uint32_t ready_timeout_ms, uint8_t attempt,
                                 char *stage_out, size_t stage_size,
                                 char *error_out, size_t error_size)
{
    char prefix[ARC_HELPER_PREFIX_LIMIT];
    int prefix_len = arc_format_helper_prefix(prefix, sizeof(prefix), nonce);
    if (prefix_len <= 0) {
        set_failure(stage_out, stage_size, "validate", error_out, error_size, "Invalid session nonce");
        return ESP_ERR_INVALID_ARG;
    }

    size_t source_len = strnlen((const char *)overtake_helper_ps1_start,
                                (size_t)(overtake_helper_ps1_end - overtake_helper_ps1_start));
    size_t payload_len = (size_t)prefix_len + source_len;
    if (payload_len == 0 || payload_len > ARC_HELPER_RESULT_LIMIT) {
        set_failure(stage_out, stage_size, "validate", error_out, error_size, "Helper payload size invalid");
        return ESP_ERR_INVALID_SIZE;
    }

    esp_err_t result = wait_for_helper_ready(ready_timeout_ms, stage_out, stage_size, error_out, error_size);
    if (result != ESP_OK) {
        return result;
    }

    drain_serial_quiet(SERIAL_ACK_DRAIN_QUIET_MS);
    arc_state_set_overtake(ARC_OVERTAKE_LAUNCHING, "helper_stage", NULL, "", attempt);

    uint8_t *payload = (uint8_t *)arc_malloc_psram_or_ram(payload_len);
    if (!payload) {
        set_failure(stage_out, stage_size, "oom", error_out, error_size, "Out of memory for helper");
        return ESP_ERR_NO_MEM;
    }
    memcpy(payload, prefix, (size_t)prefix_len);
    memcpy(payload + prefix_len, overtake_helper_ps1_start, source_len);

    uint8_t digest[32];
    char digest_hex[65];
    if (mbedtls_sha256(payload, payload_len, digest, 0) != 0) {
        set_failure(stage_out, stage_size, "helper_stage", error_out, error_size, "SHA-256 failed");
        result = ESP_FAIL;
        goto cleanup;
    }
    arc_bytes_to_lower_hex(digest, sizeof(digest), digest_hex);

    char header[ARC_HELPER_HEADER_LIMIT];
    int header_len = arc_format_helper_header(header, sizeof(header), (uint32_t)payload_len, digest_hex);
    if (header_len <= 0) {
        set_failure(stage_out, stage_size, "helper_stage", error_out, error_size, "Header formatting failed");
        result = ESP_ERR_INVALID_SIZE;
        goto cleanup;
    }

    result = cdc_write_all_timeout(ARC_HELPER_STAGE, sizeof(ARC_HELPER_STAGE) - 1, HELPER_STAGE_TIMEOUT_MS, false);
    if (result == ESP_OK) {
        result = cdc_write_all_timeout("\n", 1, HELPER_STAGE_TIMEOUT_MS, false);
    }
    if (result != ESP_OK) {
        if (!usb_interrupted(stage_out, stage_size, error_out, error_size)) {
            set_failure(stage_out, stage_size, "serial_write", error_out, error_size, "Failed writing helper stage");
        }
        goto cleanup;
    }
    result = expect_helper_marker((uint8_t)ARC_READY_ACK, HELPER_STAGE_TIMEOUT_MS,
                                  stage_out, stage_size, error_out, error_size);
    if (result != ESP_OK) {
        goto cleanup;
    }

    result = cdc_write_all_timeout(header, (size_t)header_len, HELPER_STAGE_TIMEOUT_MS, false);
    if (result != ESP_OK) {
        if (!usb_interrupted(stage_out, stage_size, error_out, error_size)) {
            set_failure(stage_out, stage_size, "serial_write", error_out, error_size, "Failed writing helper header");
        }
        goto cleanup;
    }
    result = expect_helper_marker((uint8_t)ARC_HEADER_ACK, HELPER_STAGE_TIMEOUT_MS,
                                  stage_out, stage_size, error_out, error_size);
    if (result != ESP_OK) {
        goto cleanup;
    }

    arc_state_set_overtake(ARC_OVERTAKE_LAUNCHING, "transferring", NULL, "", attempt);
    for (size_t offset = 0; offset < payload_len; offset += ARC_HELPER_CHUNK_BYTES) {
        size_t chunk = payload_len - offset;
        if (chunk > ARC_HELPER_CHUNK_BYTES) {
            chunk = ARC_HELPER_CHUNK_BYTES;
        }
        result = cdc_write_all_timeout(payload + offset, chunk, HELPER_STAGE_TIMEOUT_MS, false);
        if (result != ESP_OK) {
            if (!usb_interrupted(stage_out, stage_size, error_out, error_size)) {
                set_failure(stage_out, stage_size, "serial_write", error_out, error_size,
                            "Failed writing helper chunk");
            }
            goto cleanup;
        }
        result = expect_helper_marker((uint8_t)ARC_CHUNK_ACK, HELPER_STAGE_TIMEOUT_MS,
                                      stage_out, stage_size, error_out, error_size);
        if (result != ESP_OK) {
            goto cleanup;
        }
    }

    arc_state_set_overtake(ARC_OVERTAKE_LAUNCHING, "verifying", NULL, "", attempt);
    result = expect_helper_marker((uint8_t)ARC_VERIFIED_ACK, HELPER_STAGE_TIMEOUT_MS,
                                  stage_out, stage_size, error_out, error_size);
    if (result != ESP_OK) {
        goto cleanup;
    }
    result = expect_helper_marker((uint8_t)ARC_EXEC_ACK, HELPER_STAGE_TIMEOUT_MS,
                                  stage_out, stage_size, error_out, error_size);

cleanup:
    explicit_bzero(payload, payload_len);
    free(payload);
    return result;
}

esp_err_t arc_usb_launch_helper(const char *nonce, char *stage_out, size_t stage_size,
                                char *error_out, size_t error_size)
{
    set_failure(stage_out, stage_size, "validate", error_out, error_size, "");
    if (!arc_is_lower_hex(nonce, ARC_NONCE_LEN - 1)) {
        set_failure(stage_out, stage_size, "validate", error_out, error_size, "Invalid session nonce");
        return ESP_ERR_INVALID_ARG;
    }

    arc_state_set_overtake(ARC_OVERTAKE_LAUNCHING, "wait_usb", NULL, "", 0);
    int64_t host_deadline = arc_now_ms() + (int64_t)USB_HOST_WAIT_MS;
    while (arc_now_ms() < host_deadline) {
        if (arc_action_overtake_abort_pending()) {
            set_failure(stage_out, stage_size, "aborted", error_out, error_size, "Aborted by user");
            return ESP_ERR_INVALID_STATE;
        }
        if (arc_usb_mounted() && tud_hid_ready()) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (!arc_usb_mounted() || !tud_hid_ready()) {
        set_failure(stage_out, stage_size, "usb_host", error_out, error_size,
                    "Windows did not configure USB gadget");
        return ESP_ERR_TIMEOUT;
    }

    for (size_t i = 0; i < RUN_ATTEMPTS; ++i) {
        uint8_t attempt = (uint8_t)(i + 1);
        if (usb_interrupted(stage_out, stage_size, error_out, error_size)) {
            return ESP_ERR_INVALID_STATE;
        }

        flush_cdc_buffers();
        arc_state_set_overtake(ARC_OVERTAKE_LAUNCHING, "hid_run", NULL, "", attempt);

        esp_err_t err = hid_report(0, HID_KEY_ESCAPE);
        if (err == ESP_OK) {
            err = hid_report(KEYBOARD_MODIFIER_LEFTGUI, HID_KEY_R);
        }
        if (err != ESP_OK) {
            if (!usb_interrupted(stage_out, stage_size, error_out, error_size)) {
                set_failure(stage_out, stage_size, "hid", error_out, error_size, "USB HID Run shortcut failed");
            }
            return err;
        }

        if (!interruptible_delay_ms(RUN_DIALOG_DELAYS_MS[i], stage_out, stage_size, error_out, error_size)) {
            return ESP_ERR_INVALID_STATE;
        }

        arc_state_set_overtake(ARC_OVERTAKE_LAUNCHING, "type_boot", NULL, "", attempt);
        err = hid_type(ARC_BOOTSTRAP);
        if (err == ESP_OK) {
            err = hid_report(0, HID_KEY_ENTER);
        }
        if (err != ESP_OK) {
            if (!usb_interrupted(stage_out, stage_size, error_out, error_size)) {
                set_failure(stage_out, stage_size, "hid", error_out, error_size, "USB HID typing failed");
            }
            return err;
        }

        arc_state_set_overtake(ARC_OVERTAKE_LAUNCHING, "wait_com", NULL, "", attempt);
        char attempt_stage[32] = {0};
        char attempt_error[96] = {0};
        err = transfer_helper(nonce, RUN_ATTEMPT_WAITS_MS[i], attempt,
                              attempt_stage, sizeof(attempt_stage),
                              attempt_error, sizeof(attempt_error));
        if (err == ESP_OK) {
            set_failure(stage_out, stage_size, "complete", error_out, error_size, "");
            return ESP_OK;
        }

        set_failure(stage_out, stage_size, attempt_stage, error_out, error_size, attempt_error);
        if (!arc_stage_is_retryable(attempt_stage)) {
            return err;
        }
        ESP_LOGW(TAG, "Bootstrap attempt %u failed at %s; retrying", (unsigned)attempt, attempt_stage);
    }

    set_failure(stage_out, stage_size, "powershell_ready", error_out, error_size,
                "Windows did not open Overtake COM port");
    return ESP_ERR_TIMEOUT;
}

esp_err_t arc_usb_read_helper_hello(char *out, size_t out_size, uint32_t timeout_ms,
                                    char *stage_out, size_t stage_size,
                                    char *error_out, size_t error_size)
{
    if (!out || out_size < 2) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t header[4];
    esp_err_t err = arc_usb_read_exact(header, sizeof(header), timeout_ms);
    if (err != ESP_OK) {
        if (!usb_interrupted(stage_out, stage_size, error_out, error_size)) {
            set_failure(stage_out, stage_size, "helper_hello", error_out, error_size,
                        "Timed out waiting for Windows helper hello");
        }
        return err;
    }
    if (arc_is_error_magic(header)) {
        return read_windows_helper_error(timeout_ms, stage_out, stage_size, error_out, error_size);
    }
    uint32_t length = arc_decode_u32_le(header);
    if (length == 0 || length >= out_size) {
        set_failure(stage_out, stage_size, "helper_hello", error_out, error_size,
                    "Invalid helper hello frame size");
        return ESP_ERR_INVALID_SIZE;
    }
    err = arc_usb_read_exact(out, length, timeout_ms);
    if (err != ESP_OK) {
        if (!usb_interrupted(stage_out, stage_size, error_out, error_size)) {
            set_failure(stage_out, stage_size, "helper_hello", error_out, error_size,
                        "Helper hello payload timed out");
        }
        return err;
    }
    out[length] = '\0';
    return ESP_OK;
}

void arc_usb_end_helper(void)
{
    static const char end_msg[] = "{\"type\":\"end\"}";
    if (!arc_usb_mounted()) {
        return;
    }
    uint8_t header[4];
    arc_encode_u32_le(header, (uint32_t)(sizeof(end_msg) - 1));
    if (cdc_write_all_timeout(header, sizeof(header), CDC_END_TIMEOUT_MS, true) == ESP_OK) {
        (void)cdc_write_all_timeout(end_msg, sizeof(end_msg) - 1, CDC_END_TIMEOUT_MS, true);
    }
}

bool arc_usb_mounted(void)
{
    return !atomic_load(&s_soft_disconnected) && tud_mounted();
}

bool arc_usb_ready(void)
{
    return !atomic_load(&s_soft_disconnected) && tud_ready();
}

bool arc_usb_is_soft_disconnected(void)
{
    return atomic_load(&s_soft_disconnected);
}

/* tud_inited() guards: telemetry_task also runs on boot-error paths that never start TinyUSB, and
 * tud_disconnect()/tud_connect() index the DWC2 controller table by the (still invalid) rhport. */
void arc_usb_soft_disconnect(void)
{
    if (tud_inited() && !arc_usb_ready() && !atomic_exchange(&s_soft_disconnected, true)) {
        (void)tud_disconnect();
        ESP_LOGI(TAG, "USB soft-disconnected (battery discharge confirmed)");
    }
}

void arc_usb_soft_connect(void)
{
    if (atomic_exchange(&s_soft_disconnected, false)) {
        (void)tud_connect();
        ESP_LOGI(TAG, "USB soft-reconnected");
        arc_overtake_notify();
    }
}

void arc_usb_soft_reattach(void)
{
    if (!tud_inited() || arc_usb_ready() || atomic_exchange(&s_soft_disconnected, true)) {
        return;
    }
    (void)tud_disconnect();
    vTaskDelay(pdMS_TO_TICKS(USB_REATTACH_PULSE_MS));
    atomic_store(&s_soft_disconnected, false);
    (void)tud_connect();
    ESP_LOGI(TAG, "USB soft-reattach pulsed");
    arc_overtake_notify();
}

void arc_usb_get_status(arc_usb_status_t *out)
{
    if (!out) {
        return;
    }
    out->mounted = tud_mounted();
    out->suspended = tud_suspended();
    out->soft_disconnected = atomic_load(&s_soft_disconnected);
    out->ready = !out->soft_disconnected && tud_ready();
}

/* Runs on the TinyUSB task: never touch PM locks or the screen here. Windows resets and
 * re-enumerates the port around its own Connected Standby, so attach must not wake the badge. */
static void usb_device_event_cb(tinyusb_event_t *event, void *arg)
{
    (void)arg;
    if (!event) {
        return;
    }
    switch (event->id) {
    case TINYUSB_EVENT_ATTACHED:
        ESP_LOGI(TAG, "USB attached");
        arc_overtake_notify();
        break;
    case TINYUSB_EVENT_DETACHED:
        ESP_LOGI(TAG, "USB detached");
        break;
    case TINYUSB_EVENT_SUSPENDED:
        ESP_LOGI(TAG, "USB suspended (remote_wakeup=%d)", (int)event->suspended.remote_wakeup);
        break;
    case TINYUSB_EVENT_RESUMED:
        ESP_LOGI(TAG, "USB resumed");
        arc_overtake_notify();
        break;
    default:
        return;
    }
    arc_power_notify_usb_event();
}

esp_err_t arc_usb_start(void)
{
    tinyusb_config_t config = TINYUSB_DEFAULT_CONFIG(usb_device_event_cb);
    config.task.xCoreID = ARC_USB_TASK_CORE;
    config.descriptor.full_speed_config = s_usb_configuration_descriptor;
    config.descriptor.string = s_usb_strings;
    config.descriptor.string_count = sizeof(s_usb_strings) / sizeof(s_usb_strings[0]);
    ESP_RETURN_ON_ERROR(tinyusb_driver_install(&config), TAG, "cannot start TinyUSB");
    const tinyusb_config_cdcacm_t cdc = {
        .cdc_port = TINYUSB_CDC_ACM_0,
    };
    ESP_RETURN_ON_ERROR(tinyusb_cdcacm_init(&cdc), TAG, "cannot start CDC ACM");
    ESP_LOGI(TAG, "TinyUSB composite CDC ACM + HID ready");
    return ESP_OK;
}
