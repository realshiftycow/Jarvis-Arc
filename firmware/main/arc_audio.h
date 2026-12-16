#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*arc_audio_capture_cb_t)(uint32_t epoch, const int16_t *pcm, size_t bytes, void *ctx);
typedef void (*arc_audio_playback_ack_cb_t)(uint32_t epoch, void *ctx);

esp_err_t arc_audio_start(
    arc_audio_capture_cb_t capture_cb,
    arc_audio_playback_ack_cb_t playback_ack_cb,
    void *cb_ctx,
    char *err_out,
    size_t err_size
);

void arc_audio_stop(void);

void arc_audio_reconfigure(uint32_t epoch, bool capture, bool playback);
void arc_audio_clear_playback(void);
void arc_audio_set_muted(bool muted);

bool arc_audio_enqueue_playback(uint32_t epoch, const uint8_t *pcm_bytes, size_t length);

#ifdef __cplusplus
}
#endif
