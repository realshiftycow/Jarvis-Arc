#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t arc_ble_start(void);
void arc_ble_set_wifi_connected(bool connected);
void arc_ble_request_pair_window(void);
void arc_ble_tick(void);
void arc_ble_get_link_info(uint16_t *itvl_ms_out, uint16_t *latency_out, uint16_t *sup_ms_out);

#ifdef __cplusplus
}
#endif
