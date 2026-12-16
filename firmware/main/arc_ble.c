#include "arc_ble.h"
#include "arc.h"
#include "arc_state.h"
#include "arc_util.h"

#include <string.h>
#include "esp_bt.h"
#include "esp_coexist.h"
#include "esp_hidd.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "host/ble_gap.h"
#include "host/ble_hs.h"
#include "host/ble_hs_adv.h"
#include "host/ble_sm.h"
#include "host/ble_store.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"

#define BLE_DEVICE_NAME "Jarvis Arc"
#define BLE_HID_SVC_UUID16 0x1812U
#define BLE_PAIR_WINDOW_MS 90000LL
#define BLE_POST_BOND_HOLD_MS 10000LL
#define BLE_WIFI_LOSS_DEBOUNCE_MS 3000LL
#define BLE_PARK_ITVL_MIN 400U /* 500 ms (units of 1.25 ms) */
#define BLE_PARK_ITVL_MAX 600U /* 750 ms */
#define BLE_PARK_LATENCY 4U    /* ~3 s effective idle keepalive -> negligible 2.4 GHz airtime */
#define BLE_PARK_SUP_TIMEOUT 1000U /* 10 s supervision timeout -> phone turns hotspot off ~10 s after power-off */
#define BLE_PARK_FALLBACK_ITVL_MIN 160U /* 200 ms fallback if Android HOGP rejects 500-750 ms */
#define BLE_PARK_FALLBACK_ITVL_MAX 240U /* 300 ms */
#define BLE_PARK_FALLBACK_LATENCY 4U
#define BLE_PARK_FALLBACK_SUP_TIMEOUT 800U /* 8 s */
#define BLE_ADV_DURATION_MS 180000
/* Fast advertising while awake or pairing; slow beacon in Connected Standby to save power. */
#define BLE_ADV_FAST_ITVL_MIN BLE_GAP_ADV_ITVL_MS(40)
#define BLE_ADV_FAST_ITVL_MAX BLE_GAP_ADV_ITVL_MS(60)
#define BLE_ADV_SLOW_ITVL_MIN BLE_GAP_ADV_ITVL_MS(500)
#define BLE_ADV_SLOW_ITVL_MAX BLE_GAP_ADV_ITVL_MS(750)

void ble_store_config_init(void);

static const char *TAG = "arc_ble";

/* Consumer-Control-only HID report map (no Keyboard/Mouse usages so Android
 * never suppresses the phone's on-screen soft keyboard while connected). */
static const uint8_t s_consumer_report_map[] = {
    0x05, 0x0C, /* Usage Page (Consumer) */
    0x09, 0x01, /* Usage (Consumer Control) */
    0xA1, 0x01, /* Collection (Application) */
    0x85, 0x01, /*   Report ID (1) */
    0x15, 0x00, /*   Logical Minimum (0) */
    0x25, 0x01, /*   Logical Maximum (1) */
    0x75, 0x01, /*   Report Size (1) */
    0x95, 0x03, /*   Report Count (3) */
    0x09, 0xCD, /*   Usage (Play/Pause) */
    0x09, 0xE9, /*   Usage (Volume Increment) */
    0x09, 0xEA, /*   Usage (Volume Decrement) */
    0x81, 0x02, /*   Input (Data,Var,Abs) */
    0x75, 0x05, /*   Report Size (5) */
    0x95, 0x01, /*   Report Count (1) */
    0x81, 0x01, /*   Input (Const,Array,Abs) */
    0xC0,       /* End Collection */
};

static esp_hid_raw_report_map_t s_ble_report_maps[] = {
    {
        .data = s_consumer_report_map,
        .len = sizeof(s_consumer_report_map),
    },
};

static esp_hid_device_config_t s_ble_hid_config = {
    .vendor_id = 0x303A,
    .product_id = 0x4011,
    .version = 0x0100,
    .device_name = BLE_DEVICE_NAME,
    .manufacturer_name = "Jarvis Arc",
    .serial_number = "jarvis-arc",
    .report_maps = s_ble_report_maps,
    .report_maps_len = 1,
};

static const ble_uuid16_t s_hid_uuid16 = BLE_UUID16_INIT(BLE_HID_SVC_UUID16);

typedef enum {
    BLE_ACTION_NONE = 0,
    BLE_ACTION_START_ADV,
    BLE_ACTION_RESTART_ADV,
    BLE_ACTION_STOP_ADV,
    BLE_ACTION_PARK,
} ble_action_t;

static SemaphoreHandle_t s_lock;
static esp_hidd_dev_t *s_hid_dev;
static bool s_started;
static bool s_host_synced;
static bool s_wifi_connected;
static bool s_ble_connected;
static bool s_ble_encrypted;
static bool s_ble_parked;
static bool s_ble_park_fallback_tried;
static bool s_advertising;
static bool s_adv_slow;
static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_conn_itvl_units;
static uint16_t s_conn_latency;
static uint16_t s_conn_sup_units;
static int64_t s_wifi_down_since_ms;
static int64_t s_pair_until_ms;

static uint8_t count_bonds(void)
{
    int count = 0;
    if (ble_store_util_count(BLE_STORE_OBJ_TYPE_OUR_SEC, &count) != 0 || count < 0) {
        return 0;
    }
    return (count > 255) ? 255U : (uint8_t)count;
}

static void publish_state_from_snapshot(bool synced, bool connected, bool advertising, bool pairing)
{
    arc_ble_state_t st = ARC_BLE_OFF;
    if (connected) {
        st = ARC_BLE_CONNECTED;
    } else if (advertising) {
        st = pairing ? ARC_BLE_PAIRING : ARC_BLE_WAKING;
    }
    uint8_t bonds = synced ? count_bonds() : 0;
    arc_state_set_ble(st, bonds);
}

static int ble_gap_event_cb(struct ble_gap_event *event, void *arg);

/* Retries parking at 200-300 ms when Android HOGP rejects or tightens the 500-750 ms request. */
static int apply_park_fallback(uint16_t handle, const char *log_msg)
{
    struct ble_gap_upd_params fb = {
        .itvl_min = BLE_PARK_FALLBACK_ITVL_MIN,
        .itvl_max = BLE_PARK_FALLBACK_ITVL_MAX,
        .latency = BLE_PARK_FALLBACK_LATENCY,
        .supervision_timeout = BLE_PARK_FALLBACK_SUP_TIMEOUT,
        .min_ce_len = 0,
        .max_ce_len = 0,
    };
    int rc = ble_gap_update_params(handle, &fb);
    ESP_LOGI(TAG, "%s (rc=%d)", log_msg, rc);
    return rc;
}

static void sync_radio_state(void)
{
    ble_action_t action = BLE_ACTION_NONE;
    uint16_t park_handle = BLE_HS_CONN_HANDLE_NONE;
    bool synced = false;
    bool connected = false;
    bool advertising = false;
    bool pairing = false;
    bool adv_slow = false;
    bool standby = arc_state_is_standby();

    xSemaphoreTake(s_lock, portMAX_DELAY);
    synced = s_host_synced;
    if (synced) {
        int64_t now = arc_now_ms();
        pairing = (s_pair_until_ms > now);
        bool wifi_down_ready = !s_wifi_connected &&
                               (s_wifi_down_since_ms == 0 || (!standby && !s_ble_connected) ||
                                (now - s_wifi_down_since_ms) >= BLE_WIFI_LOSS_DEBOUNCE_MS);
        bool want_adv = pairing || wifi_down_ready;
        bool want_slow = !pairing && standby;

        if (want_adv) {
            if (!s_ble_connected && !s_advertising) {
                s_advertising = true;
                s_adv_slow = want_slow;
                action = BLE_ACTION_START_ADV;
            } else if (s_advertising && s_adv_slow != want_slow) {
                s_adv_slow = want_slow;
                action = BLE_ACTION_RESTART_ADV;
            }
        } else {
            if (s_advertising) {
                s_advertising = false;
                action = BLE_ACTION_STOP_ADV;
            } else if (s_ble_connected && s_ble_encrypted && !s_ble_parked &&
                       s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
                /* Keep BLE linked so Samsung Modes & Routines keeps Mobile Hotspot active until
                 * the badge powers off, while relaxing connection params to minimize 2.4 GHz use. */
                s_ble_parked = true;
                park_handle = s_conn_handle;
                action = BLE_ACTION_PARK;
            }
        }
        connected = s_ble_connected;
        advertising = s_advertising;
        adv_slow = s_adv_slow;
    }
    xSemaphoreGive(s_lock);

    if (action == BLE_ACTION_RESTART_ADV) {
        /* adv_stop fires no ADV_COMPLETE; EALREADY means a connect/timeout event already took over. */
        int rc = ble_gap_adv_stop();
        ESP_LOGI(TAG, "BLE adv interval -> %s (stop rc=%d)", adv_slow ? "500-750ms" : "40-60ms", rc);
        action = (rc == 0) ? BLE_ACTION_START_ADV : BLE_ACTION_NONE;
    }

    if (action == BLE_ACTION_START_ADV) {
        /* 3(flags) + 4(appearance) + 3(tx_pwr) + 4(uuid16) + 12(name) = 26 <= 31 bytes. */
        struct ble_hs_adv_fields fields;
        memset(&fields, 0, sizeof(fields));
        fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
        fields.appearance = ESP_HID_APPEARANCE_GENERIC;
        fields.appearance_is_present = 1;
        fields.tx_pwr_lvl = BLE_HS_ADV_TX_PWR_LVL_AUTO;
        fields.tx_pwr_lvl_is_present = 1;
        fields.name = (uint8_t *)BLE_DEVICE_NAME;
        fields.name_len = (uint8_t)strlen(BLE_DEVICE_NAME);
        fields.name_is_complete = 1;
        fields.uuids16 = (ble_uuid16_t *)&s_hid_uuid16;
        fields.num_uuids16 = 1;
        fields.uuids16_is_complete = 1;

        int rc = ble_gap_adv_set_fields(&fields);
        if (rc == 0) {
            struct ble_gap_adv_params adv_params;
            memset(&adv_params, 0, sizeof(adv_params));
            adv_params.conn_mode = BLE_GAP_CONN_MODE_UND;
            adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;
            adv_params.itvl_min = adv_slow ? BLE_ADV_SLOW_ITVL_MIN : BLE_ADV_FAST_ITVL_MIN;
            adv_params.itvl_max = adv_slow ? BLE_ADV_SLOW_ITVL_MAX : BLE_ADV_FAST_ITVL_MAX;
            rc = ble_gap_adv_start(BLE_OWN_ADDR_PUBLIC, NULL, BLE_ADV_DURATION_MS,
                                   &adv_params, ble_gap_event_cb, NULL);
        }
        if (rc != 0 && rc != BLE_HS_EALREADY) {
            ESP_LOGW(TAG, "BLE adv start failed: %d", rc);
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_advertising = false;
            advertising = false;
            xSemaphoreGive(s_lock);
        }
    } else if (action == BLE_ACTION_STOP_ADV) {
        (void)ble_gap_adv_stop();
    } else if (action == BLE_ACTION_PARK && park_handle != BLE_HS_CONN_HANDLE_NONE) {
        struct ble_gap_upd_params upd = {
            .itvl_min = BLE_PARK_ITVL_MIN,
            .itvl_max = BLE_PARK_ITVL_MAX,
            .latency = BLE_PARK_LATENCY,
            .supervision_timeout = BLE_PARK_SUP_TIMEOUT,
            .min_ce_len = 0,
            .max_ce_len = 0,
        };
        int rc = ble_gap_update_params(park_handle, &upd);
        ESP_LOGI(TAG, "Wi-Fi up; parking BLE wake-beacon at 500-750ms lat=4 (rc=%d)", rc);
        if (rc != 0) {
            (void)apply_park_fallback(park_handle, "BLE park fallback 200-300ms lat=4");
        }
    }

    publish_state_from_snapshot(synced, connected, advertising, pairing);
}

static int ble_gap_event_cb(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    struct ble_gap_conn_desc desc;

    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT: {
        bool ok = (event->connect.status == 0);
        uint16_t handle = event->connect.conn_handle;
        uint16_t itvl = 0, lat = 0, sup = 0;
        if (ok && ble_gap_conn_find(handle, &desc) == 0) {
            itvl = desc.conn_itvl;
            lat = desc.conn_latency;
            sup = desc.supervision_timeout;
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_advertising = false;
        s_ble_connected = ok;
        s_ble_encrypted = false;
        s_ble_parked = false;
        s_ble_park_fallback_tried = false;
        s_conn_handle = ok ? handle : BLE_HS_CONN_HANDLE_NONE;
        s_conn_itvl_units = itvl;
        s_conn_latency = lat;
        s_conn_sup_units = sup;
        xSemaphoreGive(s_lock);

        if (ok) {
            ESP_LOGI(TAG, "BLE peer connected (handle=%u itvl=%ums lat=%u sup=%ums)",
                     (unsigned)handle, (unsigned)((itvl * 5U) / 4U),
                     (unsigned)lat, (unsigned)(sup * 10U));
            /* Kick off Just Works / SC bonding so Android HOGP completes cleanly. */
            (void)ble_gap_security_initiate(handle);
            /* The phone is about to raise its hotspot. Latch a fast retry even during a scan. */
            arc_network_wake_wifi_retry();
        }
        sync_radio_state();
        return 0;
    }

    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "BLE disconnected (reason=%d)", event->disconnect.reason);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_ble_connected = false;
        s_ble_encrypted = false;
        s_ble_parked = false;
        s_ble_park_fallback_tried = false;
        s_advertising = false;
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        s_conn_itvl_units = 0;
        s_conn_latency = 0;
        s_conn_sup_units = 0;
        xSemaphoreGive(s_lock);
        sync_radio_state();
        return 0;

    case BLE_GAP_EVENT_CONN_UPDATE: {
        uint16_t handle = event->conn_update.conn_handle;
        uint16_t itvl = 0, lat = 0, sup = 0;
        if (ble_gap_conn_find(handle, &desc) == 0) {
            itvl = desc.conn_itvl;
            lat = desc.conn_latency;
            sup = desc.supervision_timeout;
        }
        bool try_fallback = false;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_conn_handle == handle) {
            s_conn_itvl_units = itvl;
            s_conn_latency = lat;
            s_conn_sup_units = sup;
            if (s_ble_parked && !s_ble_park_fallback_tried &&
                (event->conn_update.status != 0 || itvl < BLE_PARK_FALLBACK_ITVL_MIN)) {
                s_ble_park_fallback_tried = true;
                try_fallback = true;
            }
        }
        xSemaphoreGive(s_lock);
        ESP_LOGI(TAG, "BLE conn update status=%d itvl=%ums lat=%u sup=%ums",
                 event->conn_update.status, (unsigned)((itvl * 5U) / 4U),
                 (unsigned)lat, (unsigned)(sup * 10U));
        if (try_fallback) {
            (void)apply_park_fallback(handle, "BLE park rejected/tight; retrying 200-300ms lat=4");
        }
        return 0;
    }

    case BLE_GAP_EVENT_ENC_CHANGE:
        if (event->enc_change.status == 0) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_ble_encrypted = true;
            int64_t now = arc_now_ms();
            if (s_pair_until_ms > now + BLE_POST_BOND_HOLD_MS) {
                s_pair_until_ms = now + BLE_POST_BOND_HOLD_MS;
            }
            xSemaphoreGive(s_lock);
            ESP_LOGI(TAG, "BLE link encrypted/bonded (bonds=%u)", (unsigned)count_bonds());
        } else {
            ESP_LOGW(TAG, "BLE encryption failed: %d", event->enc_change.status);
        }
        sync_radio_state();
        return 0;

    case BLE_GAP_EVENT_ADV_COMPLETE:
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_advertising = false;
        xSemaphoreGive(s_lock);
        sync_radio_state();
        return 0;

    case BLE_GAP_EVENT_REPEAT_PAIRING:
        if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0) {
            ble_store_util_delete_peer(&desc.peer_id_addr);
        }
        return BLE_GAP_REPEAT_PAIRING_RETRY;

    default:
        return 0;
    }
}

static void hidd_event_cb(void *handler_args, esp_event_base_t base, int32_t id, void *event_data)
{
    (void)handler_args;
    (void)base;
    (void)event_data;
    if (id == ESP_HIDD_START_EVENT) {
        (void)ble_svc_gap_device_name_set(BLE_DEVICE_NAME);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_host_synced = true;
        xSemaphoreGive(s_lock);
        sync_radio_state();
        ESP_LOGI(TAG, "BLE HID wake-beacon ready (bonds=%u)", (unsigned)count_bonds());
    }
}

static void nimble_host_task(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

esp_err_t arc_ble_start(void)
{
    if (s_started) {
        return ESP_OK;
    }
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        return ESP_ERR_NO_MEM;
    }

    (void)esp_bt_controller_mem_release(ESP_BT_MODE_CLASSIC_BT);

    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    esp_err_t ret = esp_bt_controller_init(&bt_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "bt controller init failed: %s", esp_err_to_name(ret));
        return ret;
    }
    ret = esp_bt_controller_enable(ESP_BT_MODE_BLE);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "bt controller enable failed: %s", esp_err_to_name(ret));
        return ret;
    }
    ret = esp_nimble_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_nimble_init failed: %s", esp_err_to_name(ret));
        return ret;
    }

    /* Just Works + LE Secure Connections bonding (no PIN dialog on phone). */
    ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_NO_IO;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 0;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;

    ret = esp_hidd_dev_init(&s_ble_hid_config, ESP_HID_TRANSPORT_BLE, hidd_event_cb, &s_hid_dev);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_hidd_dev_init failed: %s", esp_err_to_name(ret));
        return ret;
    }
    (void)esp_hidd_dev_battery_set(s_hid_dev, 100);

    ble_store_config_init();
    nimble_port_freertos_init(nimble_host_task);

    s_started = true;
    return ESP_OK;
}

void arc_ble_set_wifi_connected(bool connected)
{
    if (!s_started || !s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int64_t now = arc_now_ms();
    if (connected) {
        s_wifi_connected = true;
        s_wifi_down_since_ms = 0;
    } else {
        if (s_wifi_connected) {
            /* Debounce Wi-Fi reconnect blips in standby. */
            s_wifi_down_since_ms = now;
        }
        s_wifi_connected = false;
    }
    xSemaphoreGive(s_lock);
    /* Give Wi-Fi priority on the shared 2.4 GHz radio whenever STA is connected (BLE is only an idle keepalive). */
    (void)esp_coex_preference_set(connected ? ESP_COEX_PREFER_WIFI : ESP_COEX_PREFER_BALANCE);
    sync_radio_state();
}

void arc_ble_get_link_info(uint16_t *itvl_ms_out, uint16_t *latency_out, uint16_t *sup_ms_out)
{
    uint16_t itvl = 0, lat = 0, sup = 0;
    if (s_started && s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_ble_connected) {
            itvl = (uint16_t)((s_conn_itvl_units * 5U) / 4U);
            lat = s_conn_latency;
            sup = (uint16_t)(s_conn_sup_units * 10U);
        }
        xSemaphoreGive(s_lock);
    }
    if (itvl_ms_out) {
        *itvl_ms_out = itvl;
    }
    if (latency_out) {
        *latency_out = lat;
    }
    if (sup_ms_out) {
        *sup_ms_out = sup;
    }
}

void arc_ble_request_pair_window(void)
{
    if (!s_started || !s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_pair_until_ms = arc_now_ms() + BLE_PAIR_WINDOW_MS;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "BLE pairing window opened for %lds", (long)(BLE_PAIR_WINDOW_MS / 1000LL));
    sync_radio_state();
}

void arc_ble_tick(void)
{
    if (!s_started || !s_lock) {
        return;
    }
    sync_radio_state();
}
