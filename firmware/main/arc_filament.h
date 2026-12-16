#pragma once

// Private types shared by the Filament renderer and the formation implementations.
#include "arc_gfx.h"

#include <algorithm>
#include <cmath>

namespace filament {

constexpr int W = ARC_GFX_SIZE;
constexpr int C = ARC_GFX_CENTER;
constexpr int N = 120;
constexpr int NARC = 4;
constexpr int NGL = 4;
constexpr int NRAY = 24;
constexpr int MAX_EDGES = 192;
constexpr uint8_t NO_EDGE = UINT8_MAX;
constexpr int MAX_SPARKS = 10;
constexpr int RCLIP = ARC_GFX_CLIP_RADIUS;
constexpr int RSAFE = 162;
constexpr int TILE = 16;
constexpr int TW = (W + TILE - 1) / TILE;
constexpr float PI = 3.14159265358979323846f;
constexpr float TAU = 2 * PI;
constexpr float CAM = 560;
constexpr float SCR_HW = 104;
constexpr float SCR_HH = 58.5f;

constexpr unsigned TRIG_SIZE = 256;
extern int16_t sin_lut[TRIG_SIZE];

inline float fast_trig(float radians, unsigned offset)
{
    const float phase = radians * (TRIG_SIZE / TAU);
    // Keep interpolation useful and integer conversion bounded even after long uptimes.
    if (fabsf(phase) >= 8388608.0f) return offset ? cosf(radians) : sinf(radians);
    int index = static_cast<int>(phase);
    index -= index > phase;
    const unsigned i = (static_cast<unsigned>(index) + offset) & (TRIG_SIZE - 1);
    const int base = sin_lut[i];
    return (base + (sin_lut[(i + 1) & (TRIG_SIZE - 1)] - base) * (phase - index)) * (1.0f / 32767);
}

inline float fast_sinf(float radians) { return fast_trig(radians, 0); }
inline float fast_cosf(float radians) { return fast_trig(radians, TRIG_SIZE / 4); }

inline float minf(float a, float b) { return a < b ? a : b; }
inline float maxf(float a, float b) { return a > b ? a : b; }
inline float clamp(float x, float lo = 0, float hi = 1) { return minf(hi, maxf(lo, x)); }
inline float lerp(float a, float b, float t) { return a + (b - a) * t; }
inline float length(float x, float y) { return sqrtf(x * x + y * y); }
inline float deg(float angle) { return angle * (PI / 180); }
inline float follow(float dt, float rate) { return 1 - expf(-dt * rate); }
inline void approach(float &value, float target, float amount) { value = lerp(value, target, amount); }
inline float sstep(float a, float b, float x)
{
    x = clamp((x - a) / (b - a));
    return x * x * (3 - 2 * x);
}
inline float easeOut(float x)
{
    const float q = 1 - clamp(x);
    return 1 - q * q * q;
}
inline float easeIO(float x)
{
    x = clamp(x);
    const float q = 1 - x;
    return x < .5f ? 2 * x * x : 1 - 2 * q * q;
}
inline float bez(float t, float a, float b, float c, float d)
{
    const float m = 1 - t;
    return m * m * m * a + 3 * m * m * t * b + 3 * m * t * t * c + t * t * t * d;
}
inline float hash(int v)
{
    uint32_t n = static_cast<uint32_t>(v);
    n = (n ^ (n >> 15)) * 0x2c1b3c6dU;
    n = (n ^ (n >> 12)) * 0x297a2d39U;
    return (n ^ (n >> 15)) * (1.0f / 4294967296.0f);
}
inline float h2(int a, int b)
{
    return hash(static_cast<int>(static_cast<uint32_t>(a) * 7919U + static_cast<uint32_t>(b) * 104729U + 13U));
}
inline float vnoise(float x)
{
    const int i = static_cast<int>(floorf(x));
    const float f = x - i;
    return lerp(hash(i), hash(i + 1), f * f * (3 - 2 * f));
}
inline float wrapd(float a, float b)
{
    const float distance = fabsf(a - b);
    const float d = distance <= 1 ? distance : distance <= 2 ? distance - 1 : fmodf(distance, 1);
    return d > .5f ? 1 - d : d;
}
inline float pulse(float u, float phase, float width)
{
    const float d = wrapd(u, phase);
    const float exponent = d * d * (1.0f / width);
    return exponent < 18 ? expf(-exponent) : 0;
}

struct Point {
    float x, y;
};
inline Point xy(float r, float angle) { return {C + r * fast_cosf(angle), C + r * fast_sinf(angle)}; }

struct Color {
    float r, g, b;
    Color operator*(float a) const { return {r * a, g * a, b * a}; }
    float energy() const { return r + g + b; }
};
inline Color mix(Color a, Color b, float q) { return {lerp(a.r, b.r, q), lerp(a.g, b.g, q), lerp(a.b, b.b, q)}; }
constexpr uint32_t CYAN_HEX = 0x20dbff;
constexpr uint32_t BLUE_HEX = 0x3180ff;
constexpr uint32_t GOLD_HEX = 0xffb337;
constexpr uint32_t MINT_HEX = 0x19f2a4;
constexpr uint32_t RED_HEX = 0xff395c;
constexpr uint32_t VIOLET_HEX = 0xb268ff;
constexpr uint32_t STEEL_HEX = 0x4e7791;
constexpr Color rgb(uint32_t hex) { return {float((hex >> 16) & 255), float((hex >> 8) & 255), float(hex & 255)}; }
constexpr Color CYAN = rgb(CYAN_HEX), BLUE = rgb(BLUE_HEX);
constexpr Color GOLD = rgb(GOLD_HEX), MINT = rgb(MINT_HEX);
constexpr Color RED = rgb(RED_HEX), STEEL = rgb(STEEL_HEX), VIOLET = rgb(VIOLET_HEX);
constexpr Color WHITE{219, 244, 255};

struct Palette {
    Color a, b, hot, deep;
};
constexpr Palette ringPal(Color a, Color b) { return {a, b, {220, 249, 255}, {7, 36, 88}}; }

struct Levels {
    float rms, bass, mid, high;
};
struct Arc {
    float cx = 0, cy = 0, cz = 0, r = 160, tx = 0, tz = 0;
    float ph = 0, v = 0, spd = 0, pha = NAN, span = TAU;
    float a = 0, amp = 0, wph = 0, wspd = 0, dash = 0, head = 0;
    float mix = 0, rate = 7, w = 1.7f;
    bool rim = false;
};
struct Core {
    float x = 0, y = 0, z = 0, r = 20, i = 0, streak = 0;
};
struct Beam {
    float x0 = 0, y0 = 0, z0 = 0, x1 = 0, y1 = 0, z1 = 0, a = 0;
};
struct Glint {
    float x = 0, y = 0, z = 0, r = 10, i = 0;
};
struct Frame {
    float hw = 118, hh = 69, a = 0, rx = 0, ry = 0;
};
struct Instruments {
    Core core;
    Arc arc[NARC];
    Beam beam[2];
    Glint gl[NGL];
    Frame frame;
};
struct Ray {
    float r0, r1, a;
};
struct Edge {
    uint8_t from, to;
    float alpha, target;
};
struct Spark {
    uint8_t from, to;
    float life, duration;
    int seed;
};
struct NodeTarget {
    float b = 1, s = 1, heat = 0, mix = 0, seg = 0, xa = 0, spoke = 0;
    int xl = -1;
    bool tp = false;
};
constexpr int BAND_H = 4;
constexpr int BAND_COUNT = (W + BAND_H - 1) / BAND_H;
constexpr unsigned MAX_LINES = 1600;
constexpr unsigned MAX_DISCS = 384;
constexpr uint16_t END_LINK = UINT16_MAX;

struct PixelBox {
    int16_t left, right, top, bottom;
};

struct RasterColor {
    uint32_t r, g, b;
};

struct LineCmd {
    int32_t center; // Q12 minor coordinate at first
    float inv_slope;
    uint32_t first_color, last_color;  // RGB10, sampled at the first and last major pixels
    uint16_t first, last, color_recip; // Q16 reciprocal span for channel interpolation
    int16_t slope;
    uint16_t cosine, core_reach, halo_reach, core_width;
    uint8_t halo_inv, halo_alpha, flags;
};

enum class DiscMode : uint8_t { Core, Flare, Halo, Sprite3, Sprite5, Sprite6, Sprite7 };

struct DiscCmd {
    PixelBox box;
    uint32_t color, radius2, inv_radius2;
    int16_t x, y;
    uint16_t radius_q8;
    DiscMode mode;
    uint8_t flags;
};

static_assert(sizeof(LineCmd) <= 36 && sizeof(DiscCmd) <= 28);

struct BandLink {
    uint16_t next, next_halo;
    uint8_t last_band;
};

struct BandSpan {
    uint16_t left, right;
};

struct FormScratch {
    float radius;
    float beat;
    float spark_clock;
    float flow;
    float kz;
    float kx;
    float ky;
    float p0;
    float p1;
    float p2;
    float flash_cycle;
    float sw;
    float on;
    float y;
    float rx;
    float ry;
    float develop;
    float ip;
    float t0;
    bool locked;
    float lock_at;
    float target_x, target_y;
    float glitch_y;
    float acquire;
    float cx;
    float cy;
    float glow;
    float k;
    float wobble;
    int keystroke;
    float next;
    float kf;
    bool new_keystroke;
    float stream_phases[44];
    int rune_dir;
    float flash_time;
    float key_centers[3][3];
    int key_count;
    int group_size;
    float mod;
    float tap;
    float bond;
    float angle;
    int dir;
    float born;
    float base;
    float snap_cycle;
    float tension;
    float gap;
    float gl;
    float glitch_x;
    bool lock;
    float lock_time;
    float rot;
    float wx;
    float wy;
    float scan;
    float bearing;
    float spread;
    float p;
    float breath;
    float wave;
    float open;
    float a;
    float f;
    float b;
    float err;
    float ack;
};

struct Rotation {
    float angle = 0, sine = 0, cosine = 1;
    void set(float next)
    {
        if (next == angle) return;
        angle = next;
        sine = fast_sinf(next);
        cosine = fast_cosf(next);
    }
};
struct Filament {
    uint16_t *fb = nullptr;
    uint16_t *static_fb = nullptr;
    uint32_t static_tiles[TW]{}, prev_dyn_tiles[BAND_COUNT]{}, cur_dyn_tiles[BAND_COUNT]{};
    BandSpan band_spans[BAND_COUNT];
    uint16_t halo_head[BAND_COUNT];
    int first_band = BAND_COUNT, last_band = -1;
    int previous_first_band = BAND_COUNT, previous_last_band = -1;
    BandLink links[MAX_LINES + MAX_DISCS];
    LineCmd lines[MAX_LINES];
    DiscCmd discs[MAX_DISCS];
    uint64_t static_key = 0;
    bool static_ready = false, drawing_static = false;
    lv_area_t prev_sculpture{W, W, -1, -1}, cur_sculpture;
    lv_area_t prev_instruments{W, W, -1, -1}, cur_instruments;
    lv_area_t static_dirty;
    unsigned px = 0;
    float ink = 1, vignette = 0, projection_scale = 1, projection_bias = 0;
    bool home_shade = false;
    bool whisper_shade = false;
    bool sculpture = false;
    float halo_gain = 1;
    bool light_detail = false;
    float secondary_detail = 1;
    int64_t detail_since_us = 0;
    unsigned line_count = 0, disc_count = 0, halo_discs = 0, core_estimate = 0;
    int64_t last_frame_us = 0;
    uint32_t avg_us = 0, max_us = 0;
    uint32_t step_avg_us = 0, collect_avg_us = 0, sweep_avg_us = 0, frame_interval_us = 0;
    uint32_t busy_avg_us = 0, minimum_fps_x10 = UINT32_MAX, fps_window_frames = 0;
    int64_t awake_since_us = 0, fps_window_us = 0;
    uint32_t random_state = 0x4f1bbcdc;
    uint32_t call_seq = 0, completion_seq = 0;

    float nx[N]{}, ny[N]{}, nz[N]{}, ux[N]{}, uy[N]{}, uz[N]{};
    float br[N]{}, sz[N]{}, ht[N]{}, seg[N]{}, spk[N]{}, stiff[N]{}, delay[N]{};
    Color bead_color[N]{}, drawn_color[N]{};
    float scale[N]{}, depth[N]{};
    Point projected[N]{}, trail1[N]{}, trail2[N]{};
    bool tele[N]{};
    Edge edges[MAX_EDGES]{};
    uint8_t current_edge[N];
    unsigned edge_count = 0;
    Spark sparks[MAX_SPARKS]{};
    unsigned spark_count = 0;
    Instruments T, A;
    Ray rT[NRAY]{}, rA[NRAY]{};
    NodeTarget o;
    Palette palette = ringPal(CYAN, BLUE);
    FormScratch st{};
    float X = 0, Y = 0, Z = 0;
    Rotation tilt_x, tilt_y, tilt_z;
    struct {
        float t = 0, tl = 0, dt = 1.0f / 30, yaw = 0, spinV = .2f;
        float px = 0, py = 0, curve = 1, kmul = 1, tw = 1.9f, stretch = 64;
        float sw = 1, shx = 0, shy = 0, shvx = 0, shvy = 0, rayRot = 0;
        unsigned trans = 0;
        ArcScene scene = ArcScene::Ready;
        Levels au{};
    } S;
    struct {
        float x = ARC_OVERTAKE_TARGET_CENTER, y = ARC_OVERTAKE_TARGET_CENTER;
        float mic = 0, ota = 0, ackAt = -100, errorAt = -100;
        int keys = 2, dir = 0;
        arc_ble_state_t ble = ARC_BLE_OFF;
        bool hotspot = false;
    } inp;
    ArcView view = ArcView::Hud;
    uint32_t last_desktop_call = 0;

    void init();
    void begin_frame(const ArcGfxFrame &frame, const arc_telemetry_t &state);
    bool finish_frame(ArcGfxDamage *dirty_out);
    void line(Point a, Point b, Color from, Color to, float w, float gain = 0, float reach = 0);
    void stamp(Point p, float core, float radius, Color color, float gain);
    void disc(Point p, float radius, Color color, DiscMode mode);
    void queue_primitive(const PixelBox &box, uint16_t index, bool core, bool halo);
    void flare(Point p, float radius, Color color);
    void sweep_bands(int64_t start_us);
    void draw_arc(const Arc &arc, int index);
    void draw_frame();
    void draw_thread();
    void draw_static_instruments(const ArcGfxFrame &frame, const arc_telemetry_t &state);
    void draw_dynamic_instruments(const ArcGfxFrame &frame, const arc_telemetry_t &state);
    void draw_battery(const arc_telemetry_t &state, bool charging);
    void draw_button(const ArcButtonMark &mark);
    void draw_gauge(float radius, ArcGauge gauge, Color color, float value);
    void rim_arc(float radius, float from, float to, Color color, float a, float w, float b);
    void rim_arc(float radius, float from, float to, Color color, float a, float w = .9f)
    {
        rim_arc(radius, from, to, color, a, w, a);
    }
    void tick(float r0, float r1, float angle, Color color, float gain, float w = .8f);
    void aperture(float radius, Color color, float gain);

    void select(ArcScene scene, bool retrigger);
    void step(float dt, const arc_voice_levels_t &levels);
    void ease_instruments(float dt, float e7, float e14);
    void update_edge(int from, int to, float target);
    void kick(float cx, float cy, float magnitude);
    void shake(float magnitude);
    void spark(int from, int to, float life);
    float random_unit() { return hash(static_cast<int>(++random_state)); }
    int rnd(int n) { return std::min(n - 1, static_cast<int>(random_unit() * n)); }
    float phaseAt(float at, float duration) const { return clamp((S.t - at) / duration); }
    template <typename Pick> void sparkNear(Pick pick, int tries, float life)
    {
        int from = -1, to = -1;
        float best = 1e9f;
        for (int q = 0; q < tries; ++q) {
            const auto [i, j] = pick();
            const float dx = nx[i] - nx[j], dy = ny[i] - ny[j], dz = nz[i] - nz[j];
            const float d2 = dx * dx + dy * dy + dz * dz;
            if (i != j && d2 < best) {
                best = d2;
                from = i;
                to = j;
            }
        }
        if (from >= 0) spark(from, to, life);
    }
    template <typename Configure> void arc(int index, bool rim, Configure configure)
    {
        Arc &target = T.arc[index];
        target = {};
        target.rim = rim;
        configure(target);
    }
    void beam(int index, float x0, float y0, float z0, float x1, float y1, float z1, float a)
    {
        T.beam[index] = {x0, y0, z0, x1, y1, z1, a};
    }
    void glint(int index, float x, float y, float z, float r, float i) { T.gl[index] = {x, y, z, r, i}; }
    void ray(int index, float r0, float r1, float a) { rT[index] = {r0, r1, a}; }
    void flash(float intensity, float streak)
    {
        A.core.i += intensity;
        A.core.streak += streak;
    }
    void rX(float a)
    {
        tilt_x.set(a);
        const float c = tilt_x.cosine, s = tilt_x.sine, y = Y * c - Z * s;
        Z = Y * s + Z * c;
        Y = y;
    }
    void rY(float a)
    {
        tilt_y.set(a);
        const float c = tilt_y.cosine, s = tilt_y.sine, x = X * c + Z * s;
        Z = -X * s + Z * c;
        X = x;
    }
    void rZ(float a)
    {
        tilt_z.set(a);
        const float c = tilt_z.cosine, s = tilt_z.sine, x = X * c - Y * s;
        Y = X * s + Y * c;
        X = x;
    }
    void sph(float r, float angle, float phase)
    {
        const float equator = r * fast_cosf(phase);
        X = equator * fast_cosf(angle);
        Y = -r * fast_sinf(phase);
        Z = equator * fast_sinf(angle);
    }
    Point project(float x, float y, float z, bool rim = false) const
    {
        const float s = CAM / (CAM - z) * (rim ? 1 : projection_scale);
        return {C + x * s + (rim ? 0 : S.shx), C + y * s + (rim ? 0 : S.shy + projection_bias)};
    }
    void prePaired();
    void nodePaired(int i);
    void enterThinking();
    void preThinking();
    void nodeThinking(int i);
    void enterScreenshot();
    void preScreenshot();
    void nodeScreenshot(int i);
    void prePowerShell();
    void nodePowerShell(int i);
    void enterClick();
    void preClick();
    void nodeClick(int i);
    void enterType();
    void preType();
    void nodeType(int i);
    void enterShortcut();
    void preShortcut();
    void nodeShortcut(int i);
    void enterScroll();
    void preScroll();
    void nodeScroll(int i);
    void enterAppLaunch();
    void preAppLaunch();
    void nodeAppLaunch(int i);
    void preSpeaking();
    void nodeSpeaking(int i);
    void enterFault();
    void preFault();
    void nodeFault(int i);
    void enterComplete();
    void preComplete();
    void nodeComplete(int i);
    void preWifi();
    void nodeWifi(int i);
    void preTunnel();
    void nodeTunnel(int i);
    void preReady();
    void nodeReady(int i);
    void preWaiting();
    void nodeWaiting(int i);
    void preIgnition();
    void nodeIgnition(int i);
    void enterOta();
    void preOta();
    void nodeOta(int i);
    void preListening();
    void nodeListening(int i);
    void enterUserSpeaking();
    void preUserSpeaking();
    void nodeUserSpeaking(int i);
    void preMuted();
    void nodeMuted(int i);
    void preDormant();
    void nodeDormant(int i);
    void preDesktop();
    void nodeDesktop(int i);
};

struct Formation {
    float spin, curve, brightness_rate, spring, width, stretch;
    Palette colors;
    void (Filament::*enter)();
    void (Filament::*prepare)();
    void (Filament::*node)(int);
};

const Formation &formation(ArcScene scene);

} // namespace filament
