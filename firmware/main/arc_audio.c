#include "arc_audio.h"
#include "arc_protocol.h"
#include "arc_state.h"
#include "arc_util.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bsp/esp-bsp.h"
#include "bsp_board_extra.h"
#include "esp_afe_config.h"
#include "esp_afe_sr_iface.h"
#include "esp_afe_sr_models.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define PLAYBACK_RING_SLOTS 24U
#define PLAYBACK_PREBUFFER_FRAMES 3U
#define PLAYBACK_PREBUFFER_MAX_MS 120U
#define PLAYBACK_IDLE_FLUSH_MS 120U
#define FALLBACK_READ_FRAMES 320U
#define PLAY_TASK_STACK 8192U
#define MIC_IN_TASK_STACK 8192U
#define MIC_FETCH_TASK_STACK 8192U
#define AUDIO_TASK_CAPS ARC_PSRAM_CAPS
#define AUDIO_STOP_WAIT_MS 1500U
#define ES8311_I2C_ADDR_7BIT 0x18U
#define ES7210_I2C_ADDR_7BIT 0x40U
#define CODEC_I2C_TIMEOUT_MS 100
#define AUDIO_DIAG_INTERVAL_MS 2000LL
#define AUDIO_DIAG_MIN_SAMPLES 2560U
#define AUDIO_DIAG_WRAP_THRESHOLD 48000
#define AFE_POST_GAIN_SHIFT 1
#define PCM_STATS_FORMAT "peak=%u rms=%u wraps=%u samples=%u"
#define PCM_STATS_ARGS(stats) (stats).peak, pcm_stats_rms(&(stats)), (stats).wraps, (stats).samples

#define BIT_PLAY_DONE BIT0
#define BIT_IN_DONE BIT1
#define BIT_FETCH_DONE BIT2

typedef struct {
    uint32_t epoch;
    int16_t pcm[ARC_VOICE_FRAME_SAMPLES];
} playback_slot_t;

typedef struct {
    uint64_t sum_sq;
    unsigned peak;
    unsigned wraps;
    unsigned samples;
    int16_t prev;
    bool have_prev;
} pcm_stats_t;

typedef struct {
    pcm_stats_t ref;
    pcm_stats_t mic1;
    pcm_stats_t mic2;
    unsigned feed_total_us;
    unsigned feed_max_us;
    unsigned feeds;
    unsigned rx_errors;
} afe_input_stats_t;

static const char *TAG = "arc_audio";

/* Written only by the start/stop owner (voice_task), always under s_play_lock so the
 * WS-task producers (enqueue/clear) see start/stop atomically with the playback ring. */
static bool s_started;
static bool s_codec_opened;
static bool s_session_acquired;
/* A worker missed the stop deadline: AFE/codec/session/callbacks stay alive until it is reaped. */
static bool s_teardown_fault;

static atomic_bool s_running;
static atomic_bool s_capture_on;
static atomic_bool s_playback_on;
static atomic_bool s_play_active; /* Written by playback_task, sampled by each mic task. */
static atomic_bool s_muted;
static atomic_uint_fast32_t s_active_epoch;
static atomic_uint_fast32_t s_clear_gen;

static arc_audio_capture_cb_t s_capture_cb;
static arc_audio_playback_ack_cb_t s_playback_ack_cb;
static void *s_cb_ctx;

static const esp_afe_sr_iface_t *s_afe_iface;
static esp_afe_sr_data_t *s_afe_data;
static size_t s_feed_frames;

/* Created once on first start and never freed, so a WS callback racing stop can never take a
 * deleted mutex or write a freed ring. s_play_lock is published last: non-NULL implies the rest. */
static playback_slot_t *s_play_ring;
static size_t s_play_head;
static size_t s_play_tail;
static size_t s_play_count;
static SemaphoreHandle_t s_play_lock;
static SemaphoreHandle_t s_play_sem;
static EventGroupHandle_t s_done_bits;

/* Workers never self-delete; start/stop own their handles and reap them from outside. */
static TaskHandle_t s_play_task;
static TaskHandle_t s_in_task;
static TaskHandle_t s_fetch_task;

static bool ensure_playback_primitives(void)
{
    if (s_play_lock) {
        return true;
    }
    if (!s_play_ring) {
        s_play_ring = (playback_slot_t *)arc_calloc_psram_or_ram(sizeof(playback_slot_t) * PLAYBACK_RING_SLOTS);
    }
    if (!s_play_sem) {
        s_play_sem = xSemaphoreCreateCounting(PLAYBACK_RING_SLOTS, 0);
    }
    if (!s_done_bits) {
        s_done_bits = xEventGroupCreate();
    }
    if (!s_play_ring || !s_play_sem || !s_done_bits) {
        return false;
    }
    s_play_lock = xSemaphoreCreateMutex();
    return s_play_lock != NULL;
}

static void reset_playback_ring_locked(void)
{
    s_play_head = 0;
    s_play_tail = 0;
    s_play_count = 0;
    /* Drain under the lock so the semaphore count never trails the queued frame count. */
    while (xSemaphoreTake(s_play_sem, 0) == pdTRUE) {
    }
}

static void flush_playback_ring(void)
{
    if (!s_play_lock) {
        return;
    }
    xSemaphoreTake(s_play_lock, portMAX_DELAY);
    reset_playback_ring_locked();
    xSemaphoreGive(s_play_lock);
}

static void set_started(bool started)
{
    xSemaphoreTake(s_play_lock, portMAX_DELAY);
    s_started = started;
    xSemaphoreGive(s_play_lock);
}

/* vTaskDeleteWithCaps(NULL) spawns a cleanup task in internal RAM and abort()s if that
 * allocation fails. Instead, signal completion and park until arc_audio_stop() deletes the
 * task externally, which is synchronous and allocation-free. */
static void park_worker(EventBits_t done_bit)
{
    xEventGroupSetBits(s_done_bits, done_bit);
    for (;;) {
        vTaskSuspend(NULL);
    }
}

static void emit_capture_frame(const int16_t *pcm)
{
    if (!atomic_load(&s_capture_on) || !s_capture_cb) {
        arc_state_set_mic_levels(0, 0, 0, 0);
        return;
    }
    uint32_t epoch = (uint32_t)atomic_load(&s_active_epoch);
    if (epoch == 0) {
        return;
    }
    if (atomic_load(&s_muted)) {
        static const int16_t zeros[ARC_VOICE_FRAME_SAMPLES] = {0};
        arc_state_set_mic_levels(0, 0, 0, 0);
        s_capture_cb(epoch, zeros, ARC_VOICE_FRAME_BYTES, s_cb_ctx);
        return;
    }
    arc_audio_bands_t bands;
    arc_analyze_pcm16_bands(pcm, ARC_VOICE_FRAME_SAMPLES, &bands);
    arc_state_set_mic_levels(bands.rms, bands.bass, bands.mid, bands.high);
    s_capture_cb(epoch, pcm, ARC_VOICE_FRAME_BYTES, s_cb_ctx);
}

static void playback_task(void *arg)
{
    (void)arg;
    const size_t tx_bytes = ARC_VOICE_FRAME_SAMPLES * BSP_AUDIO_VOICE_CHANNELS * sizeof(int32_t);
    int32_t *stereo32 = (int32_t *)arc_calloc_psram_or_ram(tx_bytes);
    int32_t *silence32 = (int32_t *)arc_calloc_psram_or_ram(tx_bytes);
    playback_slot_t *frame = (playback_slot_t *)arc_calloc_psram_or_ram(sizeof(*frame));
    bool need_silence_flush = false;
    bool prebuffering = true;
    uint32_t last_clear_gen = (uint32_t)atomic_load(&s_clear_gen);

    while (atomic_load(&s_running)) {
        uint32_t cur_clear = (uint32_t)atomic_load(&s_clear_gen);
        if (cur_clear != last_clear_gen) {
            last_clear_gen = cur_clear;
            atomic_store_explicit(&s_play_active, false, memory_order_relaxed);
            if (silence32) {
                size_t written = 0;
                (void)bsp_audio_voice_write(silence32, tx_bytes, &written, 60);
                (void)bsp_audio_voice_write(silence32, tx_bytes, &written, 60);
            }
            need_silence_flush = false;
            prebuffering = true;
            arc_state_set_spk_levels(0, 0, 0, 0);
        }

        if (xSemaphoreTake(s_play_sem, pdMS_TO_TICKS(PLAYBACK_IDLE_FLUSH_MS)) != pdTRUE) {
            atomic_store_explicit(&s_play_active, false, memory_order_relaxed);
            if (need_silence_flush && silence32) {
                size_t written = 0;
                (void)bsp_audio_voice_write(silence32, tx_bytes, &written, 60);
                need_silence_flush = false;
            }
            prebuffering = true;
            arc_state_set_spk_levels(0, 0, 0, 0);
            continue;
        }
        if (!atomic_load(&s_running)) {
            break;
        }

        if (prebuffering) {
            TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(PLAYBACK_PREBUFFER_MAX_MS);
            while (atomic_load(&s_running) &&
                   (uint32_t)atomic_load(&s_clear_gen) == last_clear_gen &&
                   atomic_load(&s_playback_on)) {
                xSemaphoreTake(s_play_lock, portMAX_DELAY);
                size_t queued = s_play_count;
                xSemaphoreGive(s_play_lock);
                if (queued >= PLAYBACK_PREBUFFER_FRAMES || queued == 0) {
                    break;
                }
                if ((int32_t)(xTaskGetTickCount() - deadline) >= 0) {
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(10));
            }
            prebuffering = false;
        }
        if (!atomic_load(&s_running)) {
            break;
        }

        bool have_frame = false;
        xSemaphoreTake(s_play_lock, portMAX_DELAY);
        if (s_play_count > 0 && frame) {
            *frame = s_play_ring[s_play_head];
            s_play_head = (s_play_head + 1U) % PLAYBACK_RING_SLOTS;
            s_play_count--;
            have_frame = true;
        }
        xSemaphoreGive(s_play_lock);
        if (!have_frame) {
            continue;
        }

        uint32_t active_epoch = (uint32_t)atomic_load(&s_active_epoch);
        if (!atomic_load(&s_playback_on) || frame->epoch != active_epoch || !stereo32) {
            continue;
        }

        arc_audio_bands_t bands;
        arc_analyze_pcm16_bands(frame->pcm, ARC_VOICE_FRAME_SAMPLES, &bands);
        arc_state_set_spk_levels(bands.rms, bands.bass, bands.mid, bands.high);

        for (size_t i = 0; i < ARC_VOICE_FRAME_SAMPLES; ++i) {
            int32_t sample = ((int32_t)frame->pcm[i]) * 65536;
            stereo32[i * 2U] = sample;
            stereo32[i * 2U + 1U] = sample;
        }

        size_t written = 0;
        atomic_store_explicit(&s_play_active, true, memory_order_relaxed);
        esp_err_t write_err = bsp_audio_voice_write(stereo32, tx_bytes, &written, 200);
        if (write_err != ESP_OK || written != tx_bytes) {
            static uint32_t s_write_err_cnt = 0;
            s_write_err_cnt++;
            if (s_write_err_cnt <= 3U || (s_write_err_cnt % 25U) == 0U) {
                ESP_LOGW(TAG, "I2S playback write issue: err=%s written=%u/%u (cnt=%lu)",
                         esp_err_to_name(write_err), (unsigned)written, (unsigned)tx_bytes,
                         (unsigned long)s_write_err_cnt);
            }
        }
        need_silence_flush = true;
        if (atomic_load(&s_playback_on) &&
            frame->epoch == (uint32_t)atomic_load(&s_active_epoch) &&
            s_playback_ack_cb) {
            s_playback_ack_cb(frame->epoch, s_cb_ctx);
        }
    }

    atomic_store_explicit(&s_play_active, false, memory_order_relaxed);
    if (silence32) {
        size_t written = 0;
        (void)bsp_audio_voice_write(silence32, tx_bytes, &written, 60);
    }
    arc_state_set_spk_levels(0, 0, 0, 0);
    free(frame);
    free(stereo32);
    free(silence32);
    park_worker(BIT_PLAY_DONE);
}

static inline void pcm_stats_add(pcm_stats_t *stats, int16_t sample)
{
    int32_t value = sample;
    unsigned magnitude = (unsigned)abs(value);
    if (magnitude > stats->peak) {
        stats->peak = magnitude;
    }
    stats->sum_sq += (uint32_t)(value * value);
    if (stats->have_prev && abs(value - (int32_t)stats->prev) > AUDIO_DIAG_WRAP_THRESHOLD) {
        stats->wraps++;
    }
    stats->prev = sample;
    stats->have_prev = true;
    stats->samples++;
}

static unsigned pcm_stats_rms(const pcm_stats_t *stats)
{
    if (!stats->samples) {
        return 0;
    }
    const uint32_t mean_sq = (uint32_t)(stats->sum_sq / stats->samples);
    unsigned low = 0;
    unsigned high = stats->peak;
    while (low < high) {
        unsigned mid = low + (high - low + 1U) / 2U;
        if (mid * mid <= mean_sq) {
            low = mid;
        } else {
            high = mid - 1U;
        }
    }
    return low;
}

static void pcm_stats_reset(pcm_stats_t *stats, bool playing)
{
    /* Preserve adjacent-sample comparisons across reports within the same playback window. */
    *stats = (pcm_stats_t){.prev = stats->prev, .have_prev = playing && stats->have_prev};
}

static bool audio_diag_window_due(bool playing, int64_t *next_log_ms)
{
    if (!playing) {
        bool ended = *next_log_ms != 0;
        *next_log_ms = 0;
        return ended;
    }
    int64_t now = arc_now_ms();
    if (now < *next_log_ms) {
        return false;
    }
    bool due = *next_log_ms != 0;
    *next_log_ms = now + AUDIO_DIAG_INTERVAL_MS;
    return due;
}

static void log_afe_input_stats(const afe_input_stats_t *stats)
{
    if (stats->ref.samples || stats->rx_errors) {
        ESP_LOGI(TAG, "pre-AFE ref[" PCM_STATS_FORMAT "] mic1[" PCM_STATS_FORMAT
                 "] mic2[" PCM_STATS_FORMAT "] feed avg_us=%u max_us=%u rx_errors=%u",
                 PCM_STATS_ARGS(stats->ref), PCM_STATS_ARGS(stats->mic1), PCM_STATS_ARGS(stats->mic2),
                 stats->feeds ? stats->feed_total_us / stats->feeds : 0U,
                 stats->feed_max_us, stats->rx_errors);
    }
}

static void log_afe_output_stats(const pcm_stats_t *stats)
{
    if (stats->samples) {
        ESP_LOGI(TAG, "post-AFE afe_out[" PCM_STATS_FORMAT "]", PCM_STATS_ARGS(*stats));
    }
}

static void mic_input_task(void *arg)
{
    (void)arg;
    const size_t read_frames = (s_afe_iface && s_afe_data && s_feed_frames > 0)
                                   ? s_feed_frames
                                   : FALLBACK_READ_FRAMES;
    const size_t tdm_bytes = read_frames * BSP_AUDIO_VOICE_RX_CHANNELS * sizeof(int16_t);
    int16_t *tdm = (int16_t *)arc_calloc_psram_or_ram(tdm_bytes);
    int16_t *mmr = (int16_t *)arc_calloc_psram_or_ram(read_frames * 3U * sizeof(int16_t));
    int16_t *fallback_acc = (int16_t *)arc_calloc_psram_or_ram(ARC_VOICE_FRAME_BYTES);
    size_t mmr_fill = 0;
    size_t fallback_fill = 0;
    afe_input_stats_t stats = {0};
    int64_t next_log_ms = 0;

    while (atomic_load(&s_running)) {
        if (!tdm || !mmr || !fallback_acc) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        size_t bytes_read = 0;
        esp_err_t ret = bsp_audio_voice_read(tdm, tdm_bytes, &bytes_read, 100);
        if (!atomic_load(&s_running)) {
            break;
        }
        size_t frames = ret == ESP_OK ? bytes_read / (BSP_AUDIO_VOICE_RX_CHANNELS * sizeof(int16_t)) : 0;
        bool playing = atomic_load_explicit(&s_play_active, memory_order_relaxed);
        if (playing && ret != ESP_OK) {
            stats.rx_errors++;
        }

        if (s_afe_iface && s_afe_data) {
            for (size_t i = 0; i < frames; ++i) {
                const int16_t *slots = tdm + i * BSP_AUDIO_VOICE_RX_CHANNELS;
                const int16_t mic1 = slots[BSP_AUDIO_VOICE_MIC_SLOT];
                const int16_t mic2 = slots[BSP_AUDIO_VOICE_SECOND_MIC_SLOT];
                const int16_t ref = slots[BSP_AUDIO_VOICE_REFERENCE_SLOT];
                if (playing) {
                    pcm_stats_add(&stats.ref, ref);
                    pcm_stats_add(&stats.mic1, mic1);
                    pcm_stats_add(&stats.mic2, mic2);
                }
                mmr[mmr_fill * 3U + 0U] = mic1;
                mmr[mmr_fill * 3U + 1U] = mic2;
                mmr[mmr_fill * 3U + 2U] = ref;
                mmr_fill++;
                if (mmr_fill >= read_frames) {
                    int64_t feed_start_us = playing ? esp_timer_get_time() : 0;
                    s_afe_iface->feed(s_afe_data, mmr);
                    if (playing) {
                        unsigned feed_us = (unsigned)(esp_timer_get_time() - feed_start_us);
                        stats.feed_total_us += feed_us;
                        if (feed_us > stats.feed_max_us) {
                            stats.feed_max_us = feed_us;
                        }
                        stats.feeds++;
                    }
                    mmr_fill = 0;
                }
            }
        } else {
            for (size_t i = 0; i < frames; ++i) {
                const int16_t *slots = tdm + i * BSP_AUDIO_VOICE_RX_CHANNELS;
                const int16_t mic1 = slots[BSP_AUDIO_VOICE_MIC_SLOT];
                if (playing) {
                    pcm_stats_add(&stats.ref, slots[BSP_AUDIO_VOICE_REFERENCE_SLOT]);
                    pcm_stats_add(&stats.mic1, mic1);
                    pcm_stats_add(&stats.mic2, slots[BSP_AUDIO_VOICE_SECOND_MIC_SLOT]);
                }
                fallback_acc[fallback_fill++] = mic1;
                if (fallback_fill >= ARC_VOICE_FRAME_SAMPLES) {
                    emit_capture_frame(fallback_acc);
                    fallback_fill = 0;
                }
            }
        }
        if (audio_diag_window_due(playing, &next_log_ms)) {
            if (playing || stats.ref.samples >= AUDIO_DIAG_MIN_SAMPLES) {
                log_afe_input_stats(&stats);
            }
            pcm_stats_reset(&stats.ref, playing);
            pcm_stats_reset(&stats.mic1, playing);
            pcm_stats_reset(&stats.mic2, playing);
            stats.feed_total_us = stats.feed_max_us = stats.feeds = stats.rx_errors = 0;
        }
    }

    log_afe_input_stats(&stats);
    free(fallback_acc);
    free(mmr);
    free(tdm);
    park_worker(BIT_IN_DONE);
}

static inline int16_t apply_afe_post_gain(int16_t sample)
{
    int32_t scaled = (int32_t)sample << AFE_POST_GAIN_SHIFT;
    if (scaled > INT16_MAX) {
        return INT16_MAX;
    }
    if (scaled < INT16_MIN) {
        return INT16_MIN;
    }
    return (int16_t)scaled;
}

static void mic_fetch_task(void *arg)
{
    (void)arg;
    int16_t *out_frame = (int16_t *)arc_calloc_psram_or_ram(ARC_VOICE_FRAME_BYTES);
    size_t fill = 0;
    uint32_t last_epoch = 0;
    pcm_stats_t stats = {0};
    int64_t next_log_ms = 0;

    while (atomic_load(&s_running)) {
        if (!out_frame || !s_afe_iface || !s_afe_data) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        /* Feed chunk is 1024 samples (64 ms at 16 kHz); wait >3x feed period so normal cadence never warns. */
        afe_fetch_result_t *res = s_afe_iface->fetch_with_delay(s_afe_data, pdMS_TO_TICKS(200));
        if (!atomic_load(&s_running)) {
            break;
        }
        bool valid = res && res->ret_value != ESP_FAIL && res->data && res->data_size > 0;
        size_t samples = valid ? (size_t)res->data_size / sizeof(int16_t) : 0;
        bool playing = atomic_load_explicit(&s_play_active, memory_order_relaxed);
        if (playing) {
            for (size_t i = 0; i < samples; ++i) {
                pcm_stats_add(&stats, apply_afe_post_gain(res->data[i]));
            }
        }
        if (audio_diag_window_due(playing, &next_log_ms)) {
            if (playing || stats.samples >= AUDIO_DIAG_MIN_SAMPLES) {
                log_afe_output_stats(&stats);
            }
            pcm_stats_reset(&stats, playing);
        }
        if (!valid) {
            continue;
        }
        uint32_t cur_epoch = (uint32_t)atomic_load(&s_active_epoch);
        if (cur_epoch != last_epoch) {
            fill = 0;
            last_epoch = cur_epoch;
        }
        if (!atomic_load(&s_capture_on)) {
            fill = 0;
            arc_state_set_mic_levels(0, 0, 0, 0);
            continue;
        }
        size_t pos = 0;
        while (pos < samples) {
            size_t need = ARC_VOICE_FRAME_SAMPLES - fill;
            size_t take = (samples - pos) < need ? (samples - pos) : need;
            for (size_t i = 0; i < take; ++i) {
                out_frame[fill + i] = apply_afe_post_gain(res->data[pos + i]);
            }
            fill += take;
            pos += take;
            if (fill >= ARC_VOICE_FRAME_SAMPLES) {
                emit_capture_frame(out_frame);
                fill = 0;
            }
        }
    }

    log_afe_output_stats(&stats);
    arc_state_set_mic_levels(0, 0, 0, 0);
    free(out_frame);
    park_worker(BIT_FETCH_DONE);
}

static void init_afe(void)
{
    /* Match Waveshare 1.85B XiaozhiAudioProcessor: AFE_TYPE_FD supports 2-mic + ref ("MMR").
     * AFE_TYPE_VC forces single-mic and triggers an incompatible WebRTC NS path in esp-sr 2.4.7. */
    afe_config_t *cfg = afe_config_init("MMR", NULL, AFE_TYPE_FD, AFE_MODE_LOW_COST);
    if (!cfg) {
        ESP_LOGW(TAG, "afe_config_init failed; using raw MIC1 capture");
        arc_state_set_voice_aec(false);
        return;
    }
    cfg->aec_init = true;
    cfg->se_init = true;
    cfg->ns_init = false;
    cfg->vad_init = false;
    cfg->wakenet_init = false;
    cfg->agc_init = false;
    cfg->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;
    cfg->afe_perferred_core = 1;
    cfg->afe_perferred_priority = 5;
    cfg = afe_config_check(cfg);
    const int aec_mode = cfg->aec_mode;
    const int aec_filter_length = cfg->aec_filter_length;

    s_afe_iface = esp_afe_handle_from_config(cfg);
    if (s_afe_iface) {
        s_afe_data = s_afe_iface->create_from_config(cfg);
    }
    afe_config_free(cfg);

    if (s_afe_iface && s_afe_data) {
        int chunk = s_afe_iface->get_feed_chunksize(s_afe_data);
        int ch_num = s_afe_iface->get_feed_channel_num(s_afe_data);
        if (chunk > 0 && ch_num == 3) {
            s_feed_frames = (size_t)chunk;
            arc_state_set_voice_aec(true);
            ESP_LOGI(TAG, "ESP-SR AFE FD MMR ready (feed=%u frames, ch=%d, aec_mode=%d, aec_filter_length=%d)",
                     (unsigned)s_feed_frames, ch_num, aec_mode, aec_filter_length);
            return;
        }
        s_afe_iface->destroy(s_afe_data);
    }
    s_afe_iface = NULL;
    s_afe_data = NULL;
    s_feed_frames = 0;
    arc_state_set_voice_aec(false);
    ESP_LOGW(TAG, "ESP-SR AFE unavailable; falling back to raw MIC1");
}

static unsigned free_int_kb(void)
{
    return (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024U);
}

static void log_es7210_registers(void)
{
    static const uint8_t regs[] = {0x12, 0x43, 0x44, 0x45};
    uint8_t values[sizeof(regs)];
    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = ES7210_I2C_ADDR_7BIT,
        .scl_speed_hz = 100000,
    };
    i2c_master_dev_handle_t dev;
    esp_err_t ret = bus ? i2c_master_bus_add_device(bus, &cfg, &dev) : ESP_ERR_INVALID_STATE;
    if (ret == ESP_OK) {
        for (size_t i = 0; i < sizeof(regs) && ret == ESP_OK; ++i) {
            ret = i2c_master_transmit_receive(dev, &regs[i], 1, &values[i], 1, CODEC_I2C_TIMEOUT_MS);
        }
        esp_err_t rm_ret = i2c_master_bus_rm_device(dev);
        for (unsigned attempt = 0; rm_ret == ESP_ERR_INVALID_STATE && attempt < 5U; ++attempt) {
            /* Another device on the shared bus can start a transfer before removal. */
            vTaskDelay(1);
            rm_ret = i2c_master_bus_rm_device(dev);
        }
        if (rm_ret != ESP_OK) {
            ESP_LOGW(TAG, "ES7210 diag I2C handle cleanup failed: %s", esp_err_to_name(rm_ret));
        }
    }
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "ES7210 regs: 0x12=0x%02x 0x43=0x%02x 0x44=0x%02x 0x45=0x%02x",
                 values[0], values[1], values[2], values[3]);
    } else {
        ESP_LOGW(TAG, "ES7210 register readback failed: %s", esp_err_to_name(ret));
    }
}

static void diagnose_codec_init_failure(char *err_out, size_t err_size, esp_err_t ret)
{
    if (!err_out || err_size == 0) {
        return;
    }
    esp_err_t i2s_ret = bsp_audio_init(NULL);
    if (i2s_ret != ESP_OK) {
        snprintf(err_out, err_size, "I2S init: %s (%uK)", esp_err_to_name(i2s_ret), free_int_kb());
        return;
    }
    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    if (!bus) {
        snprintf(err_out, err_size, "I2C bus NULL (%uK)", free_int_kb());
        return;
    }
    esp_err_t p8311 = i2c_master_probe(bus, ES8311_I2C_ADDR_7BIT, CODEC_I2C_TIMEOUT_MS);
    if (p8311 != ESP_OK) {
        snprintf(err_out, err_size, "ES8311 0x18: %s", esp_err_to_name(p8311));
        return;
    }
    esp_err_t p7210 = i2c_master_probe(bus, ES7210_I2C_ADDR_7BIT, CODEC_I2C_TIMEOUT_MS);
    if (p7210 != ESP_OK) {
        snprintf(err_out, err_size, "ES7210 0x40: %s", esp_err_to_name(p7210));
        return;
    }
    snprintf(err_out, err_size, "Codec init: %s (%uK)", esp_err_to_name(ret), free_int_kb());
}

static EventBits_t live_worker_bits(void)
{
    return (s_play_task ? BIT_PLAY_DONE : 0) |
           (s_in_task ? BIT_IN_DONE : 0) |
           (s_fetch_task ? BIT_FETCH_DONE : 0);
}

static void reap_worker(TaskHandle_t *task, EventBits_t done, EventBits_t done_bit)
{
    if (*task && (done & done_bit)) {
        vTaskDeleteWithCaps(*task);
        *task = NULL;
    }
}

static void release_audio_resources(void)
{
    if (s_afe_iface && s_afe_data) {
        s_afe_iface->destroy(s_afe_data);
    }
    s_afe_iface = NULL;
    s_afe_data = NULL;
    s_feed_frames = 0;
    arc_state_set_voice_aec(false);

    if (s_codec_opened) {
        (void)bsp_audio_voice_close();
        s_codec_opened = false;
    }
    if (s_session_acquired) {
        (void)bsp_extra_audio_session_release(BSP_EXTRA_AUDIO_OWNER_XIAOZHI);
        s_session_acquired = false;
    }
    s_capture_cb = NULL;
    s_playback_ack_cb = NULL;
    s_cb_ctx = NULL;
    arc_state_set_spk_levels(0, 0, 0, 0);
    arc_state_set_mic_levels(0, 0, 0, 0);
}

/* Waits up to `wait` for live workers to park, deletes the parked ones, and releases
 * AFE/codec/session only when no worker can still reference them. Returns the done bits
 * of workers that are still running (0 on full teardown) and latches s_teardown_fault. */
static EventBits_t finish_teardown(TickType_t wait)
{
    EventBits_t live = live_worker_bits();
    if (live != 0) {
        EventBits_t done = xEventGroupWaitBits(s_done_bits, live, pdFALSE, pdTRUE, wait);
        reap_worker(&s_play_task, done, BIT_PLAY_DONE);
        reap_worker(&s_in_task, done, BIT_IN_DONE);
        reap_worker(&s_fetch_task, done, BIT_FETCH_DONE);
    }
    EventBits_t stuck = live_worker_bits();
    s_teardown_fault = (stuck != 0);
    if (!s_teardown_fault) {
        release_audio_resources();
    }
    return stuck;
}

static void log_stuck_workers(const char *context, EventBits_t stuck)
{
    ESP_LOGE(TAG, "%s: audio worker(s)%s%s%s did not exit; keeping AFE/codec/session alive",
             context,
             (stuck & BIT_PLAY_DONE) ? " play" : "",
             (stuck & BIT_IN_DONE) ? " in" : "",
             (stuck & BIT_FETCH_DONE) ? " fetch" : "");
}

esp_err_t arc_audio_start(
    arc_audio_capture_cb_t capture_cb,
    arc_audio_playback_ack_cb_t playback_ack_cb,
    void *cb_ctx,
    char *err_out,
    size_t err_size
)
{
    if (err_out && err_size > 0) {
        err_out[0] = '\0';
    }
    if (s_started) {
        return ESP_OK;
    }
    if (!capture_cb) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_teardown_fault) {
        EventBits_t stuck = finish_teardown(0);
        if (stuck != 0) {
            log_stuck_workers("start refused", stuck);
            if (err_out && err_size > 0) {
                snprintf(err_out, err_size, "Audio teardown stuck");
            }
            return ESP_ERR_INVALID_STATE;
        }
    }
    if (!ensure_playback_primitives()) {
        if (err_out && err_size > 0) {
            snprintf(err_out, err_size, "Audio mem fail (%uK)", free_int_kb());
        }
        return ESP_ERR_NO_MEM;
    }

    arc_crash_mark("audio_codec");
    esp_err_t ret = bsp_extra_codec_init();
    if (ret != ESP_OK) {
        diagnose_codec_init_failure(err_out, err_size, ret);
        ESP_LOGE(TAG, "%s", (err_out && err_out[0]) ? err_out : "codec init failed");
        return ret;
    }
    arc_prefs_t prefs;
    arc_prefs_get(&prefs);
    (void)bsp_extra_codec_volume_set(prefs.volume, NULL);
    ret = bsp_extra_audio_session_acquire(BSP_EXTRA_AUDIO_OWNER_XIAOZHI);
    if (ret != ESP_OK) {
        if (err_out && err_size > 0) {
            snprintf(err_out, err_size, "Audio busy: %s", esp_err_to_name(ret));
        }
        return ret;
    }
    s_session_acquired = true;

    arc_crash_mark("audio_open");
    ret = bsp_audio_voice_open(ARC_VOICE_SAMPLE_RATE, true);
    if (ret != ESP_OK) {
        if (err_out && err_size > 0) {
            snprintf(err_out, err_size, "Voice open: %s (%uK)", esp_err_to_name(ret), free_int_kb());
        }
        ESP_LOGE(TAG, "bsp_audio_voice_open(16k) failed: %s", esp_err_to_name(ret));
        (void)bsp_extra_audio_session_release(BSP_EXTRA_AUDIO_OWNER_XIAOZHI);
        s_session_acquired = false;
        return ret;
    }
    s_codec_opened = true;
    log_es7210_registers();

    flush_playback_ring();
    s_capture_cb = capture_cb;
    s_playback_ack_cb = playback_ack_cb;
    s_cb_ctx = cb_ctx;

    atomic_store(&s_capture_on, false);
    atomic_store(&s_playback_on, false);
    atomic_store(&s_active_epoch, 0);
    atomic_store(&s_clear_gen, 0);
    atomic_store(&s_running, true);

    arc_crash_mark("afe_init");
    init_afe();

    arc_crash_mark("audio_tasks");
    xEventGroupClearBits(s_done_bits, BIT_PLAY_DONE | BIT_IN_DONE | BIT_FETCH_DONE);
    BaseType_t ok_play = xTaskCreatePinnedToCoreWithCaps(playback_task, "arc_aud_play", PLAY_TASK_STACK,
                                                         NULL, 6, &s_play_task, 0, AUDIO_TASK_CAPS);
    BaseType_t ok_in = xTaskCreatePinnedToCoreWithCaps(mic_input_task, "arc_aud_in", MIC_IN_TASK_STACK,
                                                       NULL, 6, &s_in_task, 1, AUDIO_TASK_CAPS);
    BaseType_t ok_fetch = pdPASS;
    if (s_afe_iface && s_afe_data) {
        ok_fetch = xTaskCreatePinnedToCoreWithCaps(mic_fetch_task, "arc_aud_out", MIC_FETCH_TASK_STACK,
                                                   NULL, 5, &s_fetch_task, 1, AUDIO_TASK_CAPS);
    }

    if (ok_play != pdPASS || ok_in != pdPASS || ok_fetch != pdPASS) {
        if (err_out && err_size > 0) {
            snprintf(err_out, err_size, "Audio tasks %d/%d/%d (%uK)",
                     (int)(ok_play == pdPASS), (int)(ok_in == pdPASS),
                     (int)(ok_fetch == pdPASS), free_int_kb());
        }
        arc_audio_stop();
        return ESP_ERR_NO_MEM;
    }

    set_started(true);
    return ESP_OK;
}

void arc_audio_stop(void)
{
    if (s_play_lock) {
        /* Close the producer gate first so no WS callback queues into a stopping ring. */
        xSemaphoreTake(s_play_lock, portMAX_DELAY);
        s_started = false;
        reset_playback_ring_locked();
        xSemaphoreGive(s_play_lock);
    }
    atomic_store(&s_capture_on, false);
    atomic_store(&s_playback_on, false);
    atomic_store(&s_running, false);
    if (s_play_sem) {
        (void)xSemaphoreGive(s_play_sem);
    }

    EventBits_t stuck = finish_teardown(pdMS_TO_TICKS(AUDIO_STOP_WAIT_MS));
    if (stuck != 0) {
        log_stuck_workers("stop timed out", stuck);
    }
}

void arc_audio_reconfigure(uint32_t epoch, bool capture, bool playback)
{
    atomic_store(&s_capture_on, false);
    atomic_store(&s_playback_on, false);
    flush_playback_ring();
    atomic_fetch_add(&s_clear_gen, 1);
    arc_state_set_spk_levels(0, 0, 0, 0);
    atomic_store(&s_active_epoch, epoch);
    atomic_store(&s_playback_on, playback);
    atomic_store(&s_capture_on, capture);
}

void arc_audio_clear_playback(void)
{
    if (!s_play_lock) {
        return;
    }
    xSemaphoreTake(s_play_lock, portMAX_DELAY);
    if (s_started) {
        reset_playback_ring_locked();
        atomic_fetch_add(&s_clear_gen, 1);
        arc_state_set_spk_levels(0, 0, 0, 0);
    }
    xSemaphoreGive(s_play_lock);
}

void arc_audio_set_muted(bool muted)
{
    atomic_store(&s_muted, muted);
    if (muted) {
        arc_state_set_mic_levels(0, 0, 0, 0);
    }
}

bool arc_audio_enqueue_playback(uint32_t epoch, const uint8_t *pcm_bytes, size_t length)
{
    if (!s_play_lock || !pcm_bytes || length != ARC_VOICE_FRAME_BYTES) {
        return false;
    }
    bool enqueued = false;
    xSemaphoreTake(s_play_lock, portMAX_DELAY);
    if (s_started && atomic_load(&s_playback_on) &&
        epoch == (uint32_t)atomic_load(&s_active_epoch) &&
        s_play_count < PLAYBACK_RING_SLOTS) {
        s_play_ring[s_play_tail].epoch = epoch;
        memcpy(s_play_ring[s_play_tail].pcm, pcm_bytes, ARC_VOICE_FRAME_BYTES);
        s_play_tail = (s_play_tail + 1U) % PLAYBACK_RING_SLOTS;
        s_play_count++;
        enqueued = true;
    }
    xSemaphoreGive(s_play_lock);
    if (enqueued) {
        (void)xSemaphoreGive(s_play_sem);
    }
    return enqueued;
}
