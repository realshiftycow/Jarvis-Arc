#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "arc_state.h"

#ifdef __cplusplus
#include "lvgl.h"
extern "C" {
#endif

enum {
    ARC_GFX_SIZE = 360,
    ARC_GFX_CENTER = ARC_GFX_SIZE / 2,
    ARC_GFX_CLIP_RADIUS = 174,
    ARC_GFX_TELEMETRY_RADIUS = 150,
    ARC_GFX_TELEMETRY_ROWS = 8,
    ARC_GFX_TELEMETRY_Y = 91,
    ARC_GFX_TELEMETRY_ROW_STEP = 24,
    ARC_GFX_TELEMETRY_ROW_H = 18,
    ARC_GFX_CONTROL_GAUGE_R = 144,
};

typedef struct {
    uint32_t avg_ms_x10;
    uint32_t max_ms_x10;
    uint32_t last_px;
    uint32_t halo_gain_pct;
    uint32_t step_ms_x10;
    uint32_t collect_ms_x10;
    uint32_t sweep_ms_x10;
    uint32_t fps_x10;
    uint32_t busy_ms_x10;
    uint32_t min_fps_x10;
    uint32_t light_detail;
} arc_gfx_stats_t;

void arc_gfx_get_stats(arc_gfx_stats_t *out);

#ifdef __cplusplus
}

enum class ArcView : uint8_t { Hud, Voice, Overtake, Details, Controls };

enum class ArcScene : uint8_t {
    Paired,
    Thinking,
    Screenshot,
    PowerShell,
    Click,
    Type,
    Shortcut,
    Scroll,
    AppLaunch,
    Speaking,
    Fault,
    Complete,
    Wifi,
    Tunnel,
    Ready,
    Waiting,
    Ignition,
    Ota,
    Listening,
    UserSpeaking,
    Muted,
    Dormant,
    Desktop,
    Reconnecting,
    Waking,
    Switching,
};

enum class ArcMark : uint8_t { None, Dock, Overlay, Bracket, Endpoint, Arc };

struct ArcButtonMark {
    int16_t x, y, width;
    ArcMark shape;
    bool enabled;
    uint32_t color;
};

struct ArcGauge {
    float start, end;
    uint8_t min;
};

constexpr ArcGauge ARC_VOLUME_GAUGE{150, 210, 0};
constexpr ArcGauge ARC_BRIGHTNESS_GAUGE{30, -30, 10};
constexpr int ARC_GAUGE_MAX = 100;

struct ArcGfxFrame {
    ArcView view;
    ArcScene scene;
    arc_prefs_t prefs;
    float overlay_remaining;
    const ArcButtonMark *marks;
    unsigned mark_count;
    float volume_ripple = 0;
    bool waking = false;
};

// Keep distant animation damage separate so a changing rim segment need not flush the center.
struct ArcGfxDamage {
    lv_area_t sculpture;
    lv_area_t instruments;
    lv_area_t static_layer;
};

bool arc_gfx_init(lv_image_dsc_t *out_dsc);
bool arc_gfx_render(const ArcGfxFrame &frame, const arc_telemetry_t &state, ArcGfxDamage *dirty_out);
ArcScene arc_gfx_scene(ArcView view, const arc_telemetry_t &state, int64_t now_ms);
uint32_t arc_gfx_accent(ArcScene scene);
int arc_gfx_telemetry_row_y(unsigned index);
int arc_gfx_chord_width(int center_y, int height, int radius);

#endif
