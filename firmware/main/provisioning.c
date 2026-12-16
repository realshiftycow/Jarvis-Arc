#include "arc.h"
#include "arc_util.h"

#include <string.h>
#include "esp_log.h"
#include "lwip/sockets.h"
#include "mbedtls/sha256.h"
#include "mbedtls/x509_crt.h"
#include "nvs.h"

static const char *TAG = "provisioning";
static const char *NVS_NAMESPACE = "overtake";

static esp_err_t read_string(nvs_handle_t handle, const char *key, char *value, size_t size)
{
    size_t length = size;
    esp_err_t result = nvs_get_str(handle, key, value, &length);
    if (result != ESP_OK || length < 2 || value[length - 1] != '\0') {
        ESP_LOGE(TAG, "missing or invalid provisioning field '%s'", key);
        return result == ESP_OK ? ESP_ERR_INVALID_SIZE : result;
    }
    return ESP_OK;
}

static esp_err_t read_optional_string(nvs_handle_t handle, const char *key, char *value, size_t size, bool *present)
{
    size_t length = size;
    esp_err_t result = nvs_get_str(handle, key, value, &length);
    if (result == ESP_ERR_NVS_NOT_FOUND) {
        value[0] = '\0';
        if (present) {
            *present = false;
        }
        return ESP_OK;
    }
    if (result != ESP_OK || length == 0 || value[length - 1] != '\0') {
        ESP_LOGE(TAG, "invalid optional provisioning field '%s'", key);
        return result == ESP_OK ? ESP_ERR_INVALID_SIZE : result;
    }
    if (present) {
        *present = length > 1;
    }
    return ESP_OK;
}

static bool verify_cert_pem_sha256(const char *pem, const char *expected_hex)
{
    mbedtls_x509_crt crt;
    mbedtls_x509_crt_init(&crt);
    int rc = mbedtls_x509_crt_parse(&crt, (const unsigned char *)pem, strlen(pem) + 1);
    if (rc != 0 || crt.raw.p == NULL || crt.raw.len == 0) {
        mbedtls_x509_crt_free(&crt);
        return false;
    }
    uint8_t digest[32];
    char hex[65];
    int hash_rc = mbedtls_sha256(crt.raw.p, crt.raw.len, digest, 0);
    mbedtls_x509_crt_free(&crt);
    if (hash_rc != 0) {
        return false;
    }
    arc_bytes_to_lower_hex(digest, sizeof(digest), hex);
    return arc_ct_equals(hex, expected_hex, 64);
}

esp_err_t arc_provisioning_load(arc_provisioning_t *out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    nvs_handle_t handle;
    esp_err_t result = nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle);
    if (result != ESP_OK) {
        ESP_LOGE(TAG, "no provisioning in NVS; run tools/provision.py");
        return result;
    }

#define READ_REQ(field, key) do { \
    result = read_string(handle, key, out->field, sizeof(out->field)); \
    if (result != ESP_OK) { goto done; } \
} while (0)

    READ_REQ(wifi_ssid, "wifi_ssid");
    READ_REQ(wifi_pass, "wifi_pass");
    READ_REQ(wg_private, "wg_private");
    READ_REQ(wg_peer, "wg_peer");
    result = read_optional_string(handle, "wg_psk", out->wg_psk, sizeof(out->wg_psk), NULL);
    if (result != ESP_OK) {
        goto done;
    }
    READ_REQ(wg_ip, "wg_ip");
    READ_REQ(wg_mask, "wg_mask");
    READ_REQ(wg_endpoint, "wg_endpoint");
    READ_REQ(control_host, "control_host");
    READ_REQ(overtake_token, "overtake_token");
#undef READ_REQ

    result = nvs_get_u16(handle, "wg_port", &out->wg_port);
    if (result == ESP_OK) {
        result = nvs_get_u16(handle, "control_port", &out->control_port);
    }
    if (result != ESP_OK || out->wg_port == 0 || out->control_port == 0) {
        ESP_LOGE(TAG, "missing or invalid provisioning ports");
        result = ESP_ERR_INVALID_ARG;
        goto done;
    }

    struct in_addr address;
    if (!arc_is_base64_key(out->wg_private, false) ||
        !arc_is_base64_key(out->wg_peer, false) ||
        !arc_is_base64_key(out->wg_psk, true) ||
        !arc_is_lower_hex(out->overtake_token, ARC_TOKEN_LEN - 1) ||
        inet_pton(AF_INET, out->wg_ip, &address) != 1 ||
        inet_pton(AF_INET, out->wg_mask, &address) != 1 ||
        inet_pton(AF_INET, out->wg_endpoint, &address) != 1) {
        ESP_LOGE(TAG, "provisioning validation failed");
        result = ESP_ERR_INVALID_ARG;
        goto done;
    }

    /* Optional Phase 2 voice bridge (/phone/v1) credentials. */
    bool has_voice_host = false;
    bool has_voice_token = false;
    bool has_voice_cert = false;
    bool has_voice_pem = false;
    result = read_optional_string(handle, "voice_host", out->voice_host, sizeof(out->voice_host), &has_voice_host);
    if (result == ESP_OK) {
        result = read_optional_string(handle, "voice_token", out->voice_token, sizeof(out->voice_token), &has_voice_token);
    }
    if (result == ESP_OK) {
        result = read_optional_string(handle, "voice_cert_sha", out->voice_cert_sha256,
                                      sizeof(out->voice_cert_sha256), &has_voice_cert);
    }
    if (result == ESP_OK) {
        result = read_optional_string(handle, "voice_cert_pem", out->voice_cert_pem,
                                      sizeof(out->voice_cert_pem), &has_voice_pem);
    }
    if (result != ESP_OK) {
        goto done;
    }
    esp_err_t port_err = nvs_get_u16(handle, "voice_port", &out->voice_port);
    bool has_voice_port = (port_err == ESP_OK && out->voice_port != 0);
    if (port_err != ESP_OK && port_err != ESP_ERR_NVS_NOT_FOUND) {
        result = port_err;
        goto done;
    }
    if (has_voice_host || has_voice_token || has_voice_cert || has_voice_pem || has_voice_port) {
        if (!has_voice_host || !has_voice_token || !has_voice_cert || !has_voice_pem || !has_voice_port ||
            !arc_is_lower_hex(out->voice_token, ARC_TOKEN_LEN - 1) ||
            !arc_is_lower_hex(out->voice_cert_sha256, 64) ||
            !verify_cert_pem_sha256(out->voice_cert_pem, out->voice_cert_sha256)) {
            ESP_LOGE(TAG, "incomplete or invalid voice provisioning fields");
            result = ESP_ERR_INVALID_ARG;
            goto done;
        }
        out->voice_configured = true;
    }

done:
    nvs_close(handle);
    if (result != ESP_OK) {
        explicit_bzero(out, sizeof(*out));
    }
    return result;
}
