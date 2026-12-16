#ifndef JARVIS_ARC_OTA_H
#define JARVIS_ARC_OTA_H

#include "arc.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ARC_OTA_PORT 8080U

/* Install an in-memory PSRAM ring buffer for ESP_LOG output (served via authenticated GET /logs)
 * and the failed-heap-allocation counters reported by GET /health. */
void arc_ota_log_init(void);

esp_err_t arc_ota_start(const arc_provisioning_t *provisioning);
void arc_ota_stop(void);

/* Call once after stable boot (from an internal-RAM stack task) to cancel automatic rollback. */
void arc_ota_confirm_running_app(void);

#ifdef __cplusplus
}
#endif

#endif
