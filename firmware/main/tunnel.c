#include "arc.h"
#include "arc_state.h"
#include "arc_util.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_wireguard.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define HANDSHAKE_TIMEOUT_MS 7000
#define HANDSHAKE_POLL_MS 150
#define WG_PERSISTENT_KEEPALIVE_S 25

static const char *TAG = "wireguard";
static wireguard_ctx_t s_tunnel;
static wireguard_config_t s_config = ESP_WIREGUARD_CONFIG_DEFAULT();
static atomic_bool s_up;

static esp_err_t stop_tunnel(void *context)
{
    (void)context;
    return s_tunnel.netif ? esp_wireguard_disconnect(&s_tunnel) : ESP_OK;
}

static esp_err_t start_tunnel(void *context)
{
    (void)stop_tunnel(context);
    esp_err_t result = esp_wireguard_init(&s_config, &s_tunnel);
    if (result != ESP_OK) {
        return result;
    }
    result = esp_wireguard_connect(&s_tunnel);
    if (result != ESP_OK) {
        (void)stop_tunnel(context);
    }
    return result;
}

static esp_err_t peer_up(void *context)
{
    (void)context;
    return s_tunnel.netif ? esp_wireguardif_peer_is_up(&s_tunnel) : ESP_ERR_INVALID_STATE;
}

static esp_err_t restore_route(void *context)
{
    esp_err_t result = peer_up(context);
    return result == ESP_OK ? esp_wireguard_set_default(&s_tunnel) : result;
}

static void publish_peer_state(bool up)
{
    bool was_up = atomic_exchange(&s_up, up);
    arc_state_set_wg(up ? ARC_WG_UP : ARC_WG_HANDSHAKING, NULL, NULL);
    if (was_up != up) {
        arc_voice_notify();
    }
}

esp_err_t arc_tunnel_connect(const arc_provisioning_t *provisioning)
{
    if (!provisioning) {
        return ESP_ERR_INVALID_ARG;
    }
    /* Keep wireguard logs below DEBUG so key-adjacent diagnostics stay suppressed. */
    esp_log_level_set("esp_wireguard", ESP_LOG_INFO);
    atomic_store(&s_up, false);

    char endpoint_label[64];
    snprintf(endpoint_label, sizeof(endpoint_label), "%s:%u",
             provisioning->wg_endpoint, (unsigned)provisioning->wg_port);
    arc_state_set_wg(ARC_WG_HANDSHAKING, provisioning->wg_ip, endpoint_label);

    s_config.private_key = (char *)provisioning->wg_private;
    s_config.public_key = (char *)provisioning->wg_peer;
    s_config.preshared_key = provisioning->wg_psk[0] ? (char *)provisioning->wg_psk : NULL;
    s_config.allowed_ip = (char *)provisioning->wg_ip;
    s_config.allowed_ip_mask = (char *)provisioning->wg_mask;
    s_config.endpoint = (char *)provisioning->wg_endpoint;
    s_config.port = provisioning->wg_port;
    s_config.persistent_keepalive = WG_PERSISTENT_KEEPALIVE_S;
    s_config.netif_key = "WIFI_STA_DEF";

    int64_t started_ms = arc_now_ms();
    esp_err_t result = ESP_ERR_INVALID_STATE;
    if (arc_network_wifi_is_connected()) {
        result = esp_netif_tcpip_exec(start_tunnel, NULL);
        if (result == ESP_OK) {
            result = ESP_ERR_TIMEOUT;
            while (arc_network_wifi_is_connected() && arc_now_ms() - started_ms < HANDSHAKE_TIMEOUT_MS) {
                if (esp_netif_tcpip_exec(peer_up, NULL) == ESP_OK) {
                    result = esp_netif_tcpip_exec(restore_route, NULL);
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(HANDSHAKE_POLL_MS));
            }
        }
    }

    bool wifi_up = arc_network_wifi_is_connected();
    wifi_ap_record_t ap = {0};
    char rssi[16] = "unavailable";
    if (wifi_up && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        snprintf(rssi, sizeof(rssi), "%d dBm", ap.rssi);
    }
    long long elapsed_ms = arc_now_ms() - started_ms;
    if (!wifi_up) {
        result = ESP_ERR_INVALID_STATE;
    }
    if (result == ESP_OK) {
        ESP_LOGI(TAG, "Peer authenticated in %lld ms (Wi-Fi up, RSSI %s)", elapsed_ms, rssi);
        publish_peer_state(true);
    } else {
        ESP_LOGW(TAG, "Connect failed after %lld ms: %s (Wi-Fi %s, RSSI %s)", elapsed_ms,
                 esp_err_to_name(result), wifi_up ? "up" : "down", rssi);
        (void)esp_netif_tcpip_exec(stop_tunnel, NULL);
        arc_state_set_wg(wifi_up ? ARC_WG_FAILED : ARC_WG_DOWN, NULL, NULL);
    }
    return result;
}

void arc_tunnel_disconnect(void)
{
    atomic_store(&s_up, false);
    (void)esp_netif_tcpip_exec(stop_tunnel, NULL);
    arc_state_set_wg(ARC_WG_DOWN, NULL, NULL);
}

esp_err_t arc_tunnel_restore_route(void)
{
    if (!arc_tunnel_is_up()) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t result = esp_netif_tcpip_exec(restore_route, NULL);
    if (result != ESP_OK && arc_network_wifi_is_connected()) {
        publish_peer_state(false);
    }
    return result;
}

bool arc_tunnel_is_up(void)
{
    return arc_network_wifi_is_connected() && atomic_load(&s_up);
}

void arc_tunnel_poll_state(void)
{
    if (arc_network_wifi_is_connected()) {
        bool up = esp_netif_tcpip_exec(peer_up, NULL) == ESP_OK;
        if (up && !atomic_load(&s_up)) {
            up = esp_netif_tcpip_exec(restore_route, NULL) == ESP_OK;
        }
        publish_peer_state(up);
    }
}
