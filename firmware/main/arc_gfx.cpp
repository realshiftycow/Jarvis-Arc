#include "arc_filament.h"
#include "arc_util.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <new>
#include <utility>
#include "esp_timer.h"
#include "esp_attr.h"

namespace filament {

constexpr int PX_TARGET = 37000;
constexpr int PX_BUDGET = 45000;
constexpr int RENDER_TARGET_US = 14000;
constexpr int HALO_RESERVE_US = 1000;
constexpr float MIN_HALO_GAIN = .03f;
constexpr int64_t ACTION_HOLD_MS = 850;
constexpr float AUDIO_LEVEL_SCALE = 1.0f / 1000;
constexpr float FADE_EDGE_MIN = .012f;

constexpr int ALPHA_ONE = 256;
constexpr int LINE_UNIT = 4096;
constexpr int DISC_UNIT = 32;
constexpr int LOOKUP_SIZE = 64;
constexpr int HOME_Y = 170, HOME_INNER = 77, HOME_OUTER = 88;
constexpr int HOME_FADE_Y = 225, HOME_BOTTOM = 240;
constexpr int WHISPER_Y = 282, WHISPER_FULL_Y = 293;
constexpr int VIGNETTE_INNER2 = 1400, VIGNETTE_OUTER2 = 17500;
constexpr int CIRCLE_STEPS = 28;
constexpr uint32_t DISC_NORMALIZE = (LOOKUP_SIZE - 1) << 21;
constexpr unsigned MAX_HALO_DISCS = N + NARC + NGL * 2 + 8;

struct BandScratch {
    uint16_t pixels[BAND_H * W];
    uint16_t head[BAND_COUNT];
    uint8_t span_hw[W];
    uint8_t sqrt_lut[LOOKUP_SIZE];
    uint8_t home_hw[2 * HOME_OUTER];
    int8_t sprite_alpha[3 * 3 + 5 * 5 + 6 * 6 + 7 * 7];
};

// Keep the blend surface and lookup tables on the CPU's DRAM bus.
alignas(16) static DRAM_ATTR BandScratch scratch;
DRAM_ATTR int16_t sin_lut[TRIG_SIZE];

constexpr unsigned SPRITE_SIZES[] = {3, 5, 6, 7};
constexpr unsigned SPRITE_OFFSETS[] = {0, 3 * 3, 3 * 3 + 5 * 5, 3 * 3 + 5 * 5 + 6 * 6};
constexpr float SPRITE_RADII[] = {1.35f, 2.10f, 2.65f, 3.35f};
static DRAM_ATTR const uint8_t BAYER[] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};
static_assert(BAND_COUNT <= UINT8_MAX && TILE % BAND_H == 0 && TW < 32);
static_assert(MAX_LINES + MAX_DISCS < END_LINK);
constexpr int WK[] = {3, 5, 9, 7};
constexpr int DK[] = {30, 36, 24, 40};
static Filament *renderer;
static std::atomic<uint32_t> avg_ms_x10, max_ms_x10, last_px, halo_gain_pct;
static std::atomic<uint32_t> step_ms_x10, collect_ms_x10, sweep_ms_x10, fps_x10, last_render_ms;
static std::atomic<uint32_t> busy_ms_x10, min_fps_x10;
static std::atomic<uint32_t> detail_tier;

/* Spring simulation and shared instruments. */
void Filament::init()
{
    std::fill_n(current_edge, N, NO_EDGE);
    for (int y = 0; y < W; ++y) {
        const float dy = y + .5f - C;
        const float chord = RCLIP * RCLIP - dy * dy;
        const float half = sqrtf(maxf(0, chord));
        scratch.span_hw[y] = chord > 0 ? static_cast<uint8_t>(half + .5f) : 0;
    }
    for (int i = 0; i < LOOKUP_SIZE; ++i) {
        const float u = static_cast<float>(i) / (LOOKUP_SIZE - 1);
        scratch.sqrt_lut[i] = static_cast<uint8_t>(255 * sqrtf(u) + .5f);
    }
    for (int y = 0; y < 2 * HOME_OUTER; ++y) {
        const float dy = y + .5f - HOME_OUTER;
        scratch.home_hw[y] = static_cast<uint8_t>(sqrtf(HOME_OUTER * HOME_OUTER - dy * dy) + .5f);
    }
    for (unsigned i = 0; i < TRIG_SIZE; ++i) {
        sin_lut[i] = static_cast<int16_t>(lroundf(32767 * sinf(TAU * i / TRIG_SIZE)));
    }
    for (unsigned i = 0; i < std::size(SPRITE_SIZES); ++i) {
        const unsigned size = SPRITE_SIZES[i];
        for (unsigned y = 0; y < size; ++y) {
            for (unsigned x = 0; x < size; ++x) {
                // Store one quadrant on a half-pixel grid. The rasterizer reflects it around the bead.
                const float distance = .5f * sqrtf(x * x + y * y);
                scratch.sprite_alpha[SPRITE_OFFSETS[i] + y * size + x] =
                    static_cast<int8_t>(lroundf(32 * (SPRITE_RADII[i] - distance)));
            }
        }
    }
    for (int i = 0; i < N; ++i) {
        const float angle = hash(i * 3 + 1) * TAU, r = 30 + 110 * hash(i * 7 + 2);
        nx[i] = r * cosf(angle);
        ny[i] = r * sinf(angle);
        nz[i] = (hash(i * 5 + 3) - .5f) * 160;
        stiff[i] = 1 + .18f * sinf(i * (TAU * 2.5f / N) + 1);
        sz[i] = 1;
        tele[i] = true;
        bead_color[i] = {0, 200, 160};
    }
}

void Filament::select(ArcScene scene, bool retrigger)
{
    const bool morph = S.scene != scene || S.trans == 0;
    if (!morph && !retrigger) return;
    S.scene = scene;
    S.tl = 0;
    st = {};
    if (morph) {
        ++S.trans;
        S.sw = -S.sw;
        const unsigned mode = S.trans % 3;
        const float p1 = hash(S.trans * 17) * TAU, p2 = hash(S.trans * 29) * TAU;
        for (int i = 0; i < N; ++i) {
            const float u = static_cast<float>(i) / N;
            delay[i] = mode == 0 ? u * .24f : mode == 1 ? (1 - u) * .24f : fabsf(u - .5f) * .46f;
            ux[i] += -ny[i] * 2.4f * S.sw + fast_sinf(u * TAU * 2 + p1) * 26;
            uy[i] += nx[i] * 2.4f * S.sw + fast_cosf(u * TAU * 2 + p1) * 26;
            uz[i] += fast_sinf(u * TAU * 3 + p2) * 70;
        }
        if (S.trans > 1) {
            flash(.45f, .25f);
            halo_gain = minf(halo_gain, .3f);
        }
    }
    const auto enter = formation(scene).enter;
    if (enter) (this->*enter)();
}

void Filament::kick(float cx, float cy, float magnitude)
{
    for (int i = 0; i < N; ++i) {
        const float dx = nx[i] - cx, dy = ny[i] - cy;
        const float d = length(dx, dy) + .001f, f = magnitude / (1 + d / 70);
        ux[i] += dx / d * f;
        uy[i] += dy / d * f;
        uz[i] += (hash(i * 13 + S.trans) - .5f) * f * .6f;
    }
}

void Filament::shake(float magnitude)
{
    const float a = random_unit() * TAU;
    S.shvx += fast_cosf(a) * magnitude * 40;
    S.shvy += fast_sinf(a) * magnitude * 40;
}

void Filament::spark(int from, int to, float life)
{
    if (spark_count < MAX_SPARKS && from != to) {
        sparks[spark_count++] = {static_cast<uint8_t>(from), static_cast<uint8_t>(to), life, life, rnd(1000000)};
    }
}

void Filament::update_edge(int from, int to, float target)
{
    uint8_t &current = current_edge[from];
    if (current != NO_EDGE && edges[current].to == to) {
        edges[current].target = target;
        return;
    }
    unsigned index = edge_count;
    if (edge_count < MAX_EDGES) {
        ++edge_count;
    } else {
        // At most N links can be live. Reuse the weakest fading link if several morphs overlap.
        float weakest = INFINITY;
        for (unsigned i = 0; i < edge_count; ++i) {
            const Edge &edge = edges[i];
            if (edge.target == 0 && current_edge[edge.from] != i && edge.alpha < weakest) {
                weakest = edge.alpha;
                index = i;
            }
        }
        if (index == edge_count) return;
    }
    edges[index] = {static_cast<uint8_t>(from), static_cast<uint8_t>(to), 0, target};
    current = static_cast<uint8_t>(index);
}

void Filament::step(float dt, const arc_voice_levels_t &levels)
{
    const Formation &f = formation(S.scene);
    S.t += dt;
    S.tl += dt;
    S.dt = dt;
    const float e5 = follow(dt, 5), e7 = follow(dt, 7), e14 = follow(dt, 14);
    const float aim = follow(dt, 6.5f);
    approach(S.px, (inp.x - .5f) * 2 * SCR_HW, aim);
    approach(S.py, (inp.y - .5f) * 2 * SCR_HH, aim);
    approach(S.spinV, f.spin, follow(dt, 2.5f));
    S.yaw += S.spinV * dt;
    approach(S.curve, f.curve, e5);
    approach(S.kmul, f.spring, e5);
    approach(S.tw, f.width, e5);
    approach(S.stretch, f.stretch, e5);
    S.rayRot += dt * .12f;

    const bool speaking = S.scene == ArcScene::Speaking;
    const float rms = speaking ? levels.spk_rms * AUDIO_LEVEL_SCALE : 0;
    if (rms != S.au.rms) approach(S.au.rms, rms, follow(dt, rms > S.au.rms ? 30 : 9));
    if (speaking || S.au.bass != 0) approach(S.au.bass, speaking ? levels.spk_bass * AUDIO_LEVEL_SCALE : 0, e14);
    if (speaking || S.au.mid != 0)
        approach(S.au.mid, speaking ? levels.spk_mid * AUDIO_LEVEL_SCALE : 0, follow(dt, 20));
    if (speaking || S.au.high != 0)
        approach(S.au.high, speaking ? levels.spk_high * AUDIO_LEVEL_SCALE : 0, follow(dt, 28));
    const float error = S.scene == ArcScene::Desktop ? 1 - phaseAt(inp.errorAt, .88f) : 0;
    const Color ca = mix(f.colors.a, RED, error * .97f);
    const Color cb = mix(f.colors.b, RED, error * .97f);
    palette.a = mix(palette.a, ca, e5);
    palette.b = mix(palette.b, cb, e5);
    palette.hot = mix(palette.hot, f.colors.hot, e5);
    palette.deep = mix(palette.deep, f.colors.deep, e5);

    T.core = {};
    T.core.i = .2f;
    for (Arc &a : T.arc) {
        a.a = a.head = a.amp = 0;
        a.rate = 7;
    }
    for (Glint &g : T.gl)
        g.i = 0;
    for (Beam &b : T.beam)
        b.a = 0;
    T.frame.a = 0;
    for (Ray &r : rT)
        r.a = 0;
    (this->*f.prepare)();

    // Bound the integration step without slowing the animation clock on long frames.
    const float h = minf(dt, .045f);
    const bool morphing = S.tl < .6f;
    const bool heavy = S.scene == ArcScene::Speaking || S.scene == ArcScene::Paired ||
                       S.scene == ArcScene::Listening || S.scene == ArcScene::Screenshot;
    const float detail_step = dt * 5;
    secondary_detail = clamp(secondary_detail + (light_detail && (heavy || morphing) ? -detail_step : detail_step));
    const float spring = 118 * S.kmul * h, damping = 13.4f * sqrtf(S.kmul) * h;
    const float eb = follow(dt, f.brightness_rate), ec = follow(dt, 6);
    const float limit = maxf(120, RSAFE - fabsf(S.shx) - fabsf(S.shy));
    for (unsigned i = 0; i < edge_count; ++i)
        edges[i].target = 0;
    for (int i = 0; i < N; ++i) {
        o = {};
        X = Y = Z = 0;
        (this->*f.node)(i);
        const float dx = X - nx[i], dy = Y - ny[i], dz = Z - nz[i];
        if (o.tp || (o.b < .03f && br[i] < .06f && dx * dx + dy * dy + dz * dz > 900)) {
            nx[i] = X;
            ny[i] = Y;
            nz[i] = Z;
            ux[i] = uy[i] = uz[i] = 0;
            tele[i] = true;
            if (o.tp) br[i] = 0;
        } else {
            const float k = spring * stiff[i] * (.12f + .88f * sstep(0, .22f, S.tl - delay[i]));
            ux[i] += dx * k - ux[i] * damping;
            uy[i] += dy * k - uy[i] * damping;
            uz[i] += dz * k - uz[i] * damping;
            nx[i] += ux[i] * h;
            ny[i] += uy[i] * h;
            nz[i] += uz[i] * h;
        }
        nz[i] = minf(nz[i], 260);
        const float allowed = limit * (CAM - nz[i]) / CAM;
        const float r2 = nx[i] * nx[i] + ny[i] * ny[i];
        if (r2 > allowed * allowed) {
            const float scale = allowed / sqrtf(r2);
            nx[i] *= scale;
            ny[i] *= scale;
        }
        approach(br[i], o.b, eb);
        approach(sz[i], o.s, eb);
        approach(ht[i], clamp(o.heat), e14);
        bead_color[i] = mix(bead_color[i], mix(ca, cb, clamp(o.mix)), ec);
        approach(seg[i], o.seg, e7);
        approach(spk[i], o.spoke, e7);
        if (o.xl >= 0 && o.xa > .004f) update_edge(i, o.xl, o.xa);
    }
    for (unsigned i = 0; i < edge_count;) {
        Edge &e = edges[i];
        approach(e.alpha, e.target, e7);
        if (e.target != 0 || e.alpha >= FADE_EDGE_MIN) {
            ++i;
            continue;
        }
        if (current_edge[e.from] == i) current_edge[e.from] = NO_EDGE;
        --edge_count;
        const Edge last = edges[edge_count];
        if (current_edge[last.from] == edge_count) current_edge[last.from] = static_cast<uint8_t>(i);
        e = last;
    }

    ease_instruments(dt, e7, e14);
    S.shvx += (-S.shx * 520 - S.shvx * 24) * h;
    S.shvy += (-S.shy * 520 - S.shvy * 24) * h;
    S.shx += S.shvx * h;
    S.shy += S.shvy * h;
    for (unsigned i = 0; i < spark_count;) {
        sparks[i].life -= dt;
        if (sparks[i].life <= 0)
            sparks[i] = sparks[--spark_count];
        else
            ++i;
    }
}

void Filament::ease_instruments(float dt, float e7, float e14)
{
    const float e9 = follow(dt, 9), e16 = follow(dt, 16), e4 = follow(dt, 4);
    Core &c = A.core;
    const Core &tc = T.core;
    approach(c.x, tc.x, e9);
    approach(c.y, tc.y, e9);
    approach(c.z, tc.z, e9);
    approach(c.r, tc.r, e7);
    approach(c.i, tc.i, e7);
    approach(c.streak, tc.streak, e7);
    for (int i = 0; i < NARC; ++i) {
        Arc &a = A.arc[i];
        const Arc &t = T.arc[i];
        const bool hidden = a.a < .03f;
        const float q = hidden ? 1 : follow(dt, t.rate);
        a.rim = t.rim;
        approach(a.cx, t.cx, q);
        approach(a.cy, t.cy, q);
        approach(a.cz, t.cz, q);
        approach(a.r, t.r, q);
        approach(a.tx, t.tx, q);
        approach(a.tz, t.tz, q);
        approach(a.span, t.span, q);
        approach(a.amp, t.amp, q);
        approach(a.dash, t.dash, q);
        approach(a.head, t.head, q);
        approach(a.mix, t.mix, q);
        approach(a.w, t.w, q);
        approach(a.a, t.a, follow(dt, maxf(8, t.rate)));
        if (!std::isnan(t.pha)) {
            float d = t.pha - a.ph;
            d -= TAU * roundf(d / TAU);
            a.ph += d * (hidden ? 1 : e14);
            a.v = 0;
        } else {
            approach(a.v, t.spd, e4);
            a.ph = fmodf(a.ph + a.v * dt, TAU);
        }
        a.wph = fmodf(a.wph + t.wspd * dt, TAU);
    }
    for (unsigned i = 0; i < std::size(A.beam); ++i) {
        Beam &a = A.beam[i];
        const Beam &t = T.beam[i];
        const float q = a.a < .03f ? 1 : e9;
        approach(a.x0, t.x0, q);
        approach(a.y0, t.y0, q);
        approach(a.z0, t.z0, q);
        approach(a.x1, t.x1, q);
        approach(a.y1, t.y1, q);
        approach(a.z1, t.z1, q);
        approach(a.a, t.a, e9);
    }
    for (int i = 0; i < NGL; ++i) {
        Glint &a = A.gl[i];
        const Glint &t = T.gl[i];
        const float q = a.i < .03f ? 1 : e14;
        if (t.i > 0) {
            approach(a.x, t.x, q);
            approach(a.y, t.y, q);
            approach(a.z, t.z, q);
            approach(a.r, t.r, q);
        }
        approach(a.i, t.i, e9);
    }
    Frame &a = A.frame;
    const Frame &t = T.frame;
    const float q = a.a < .03f ? 1 : e7;
    approach(a.hw, t.hw, q);
    approach(a.hh, t.hh, q);
    approach(a.rx, t.rx, q);
    approach(a.ry, t.ry, q);
    approach(a.a, t.a, e7);
    for (int i = 0; i < NRAY; ++i) {
        Ray &a = rA[i];
        const Ray &t = rT[i];
        const float q = a.a < .03f ? 1 : e16;
        approach(a.r0, t.r0, q);
        approach(a.r1, t.r1, q);
        approach(a.a, t.a, e16);
    }
}

/* RGB565 raster. Restore dynamic tiles from the static backing wherever the layers overlap. */
constexpr lv_area_t EMPTY_DAMAGE{W, W, -1, -1};

inline void extend_area(lv_area_t &area, int32_t x1, int32_t y1, int32_t x2, int32_t y2)
{
    area.x1 = std::min(area.x1, x1);
    area.y1 = std::min(area.y1, y1);
    area.x2 = std::max(area.x2, x2);
    area.y2 = std::max(area.y2, y2);
}

static uint32_t instrument_accent(const ArcGfxFrame &frame)
{
    return frame.view == ArcView::Overtake && frame.overlay_remaining > 0 ? MINT_HEX : arc_gfx_accent(frame.scene);
}

static bool battery_charging(const arc_telemetry_t &s) { return s.battery_ready && s.battery_ma > 0; }

static uint64_t static_instrument_key(const ArcGfxFrame &frame, const arc_telemetry_t &s)
{
    // Hash only the inputs that determine the cached drawing. Feed fields individually to avoid padding.
    uint64_t key = 14695981039346656037ULL;
    const auto include = [&key](uint32_t value) { key = (key ^ value) * 1099511628211ULL; };
    include(static_cast<unsigned>(frame.view));
    switch (frame.view) {
    case ArcView::Hud:
        include(instrument_accent(frame));
        include(s.ota_active);
        if (s.ota_active) {
            include(s.ota_percent);
        } else {
            include(s.battery_ready);
            include(s.battery_percent);
            include(battery_charging(s));
            include(s.usb_mounted);
            include(s.wg_state);
            include(s.voice_paused);
            include(arc_voice_can_start(&s));
        }
        break;
    case ArcView::Details:
        include(s.wifi_state);
        include(s.wg_state);
        include(s.usb_mounted);
        include(s.ble_state);
        include(s.voice_state == ARC_VOICE_ERROR);
        include(s.voice_muted || s.voice_paused);
        include(arc_voice_is_live(&s));
        include(s.battery_ready);
        include(s.battery_percent < 15);
        include(battery_charging(s));
        break;
    case ArcView::Controls:
        include(frame.prefs.volume);
        include(frame.prefs.brightness);
        break;
    case ArcView::Overtake:
        include(frame.scene == ArcScene::Paired && frame.overlay_remaining <= 0);
        [[fallthrough]];
    default:
        include(frame.overlay_remaining > 0);
        if (frame.overlay_remaining > 0) include(instrument_accent(frame));
        break;
    }
    include(frame.mark_count);
    for (unsigned i = 0; i < frame.mark_count; ++i) {
        const auto &m = frame.marks[i];
        include(m.x);
        include(m.y);
        include(m.width);
        include(static_cast<unsigned>(m.shape));
        include(m.enabled);
        include(m.color);
    }
    return key;
}

static void transfer_tile_runs(uint16_t *dest, const uint16_t *source, int y0, int y_end, uint32_t mask)
{
    while (mask) {
        const int first = __builtin_ctz(mask);
        const int end = __builtin_ctz(~(mask >> first)) + first;
        mask &= ~(((1U << (end - first)) - 1) << first);
        const int x = first * TILE;
        const size_t bytes = (std::min(W, end * TILE) - x) * sizeof(*dest);
        for (int y = y0; y < y_end; ++y) {
            const int offset = y * W + x;
            if (source)
                std::memcpy(dest + offset, source + offset, bytes);
            else
                std::memset(dest + offset, 0, bytes);
        }
    }
}

void Filament::begin_frame(const ArcGfxFrame &frame, const arc_telemetry_t &state)
{
    px = line_count = disc_count = halo_discs = core_estimate = 0;
    std::fill_n(scratch.head, BAND_COUNT, END_LINK);
    std::fill_n(halo_head, BAND_COUNT, END_LINK);
    std::fill_n(band_spans, BAND_COUNT, BandSpan{W, 0});
    std::fill_n(cur_dyn_tiles, BAND_COUNT, 0);
    first_band = BAND_COUNT;
    last_band = -1;
    cur_sculpture = cur_instruments = static_dirty = EMPTY_DAMAGE;
    const uint64_t key = static_instrument_key(frame, state);
    const bool rebuild = !static_ready || key != static_key;
    uint32_t old_static[TW];
    if (rebuild) {
        static_ready = true;
        static_key = key;
        for (int row = 0; row < TW; ++row) {
            old_static[row] = static_tiles[row];
            transfer_tile_runs(static_fb, nullptr, row * TILE, std::min(W, (row + 1) * TILE), static_tiles[row]);
            static_tiles[row] = 0;
        }
        drawing_static = true;
        sculpture = false;
        draw_static_instruments(frame, state);
        drawing_static = false;

        for (int row = 0; row < TW; ++row) {
            uint32_t changed = old_static[row] | static_tiles[row];
            while (changed) {
                const int x = __builtin_ctz(changed) * TILE;
                changed &= changed - 1;
                const int x_end = std::min(W, x + TILE);
                const size_t bytes = (x_end - x) * sizeof(*fb);
                const int y_end = std::min(W, (row + 1) * TILE);
                for (int y = row * TILE; y < y_end; ++y) {
                    const int offset = y * W + x;
                    if (std::memcmp(fb + offset, static_fb + offset, bytes) != 0) {
                        std::memcpy(fb + offset, static_fb + offset, bytes);
                        extend_area(static_dirty, x, y, x_end - 1, y);
                    }
                }
            }
        }
    }
}

bool Filament::finish_frame(ArcGfxDamage *dirty_out)
{
    extend_area(prev_sculpture, cur_sculpture.x1, cur_sculpture.y1, cur_sculpture.x2, cur_sculpture.y2);
    extend_area(prev_instruments, cur_instruments.x1, cur_instruments.y1, cur_instruments.x2, cur_instruments.y2);
    if (dirty_out) *dirty_out = {prev_sculpture, prev_instruments, static_dirty};
    const bool dirty = prev_sculpture.x1 <= prev_sculpture.x2 || prev_instruments.x1 <= prev_instruments.x2 ||
                       static_dirty.x1 <= static_dirty.x2;
    prev_sculpture = cur_sculpture;
    prev_instruments = cur_instruments;
    std::memcpy(prev_dyn_tiles, cur_dyn_tiles, sizeof(prev_dyn_tiles));
    return dirty;
}

enum RasterFlags : uint8_t { HomeClip = 1, Sculpture = 2, Vertical = 4 };

static inline int fixed(float value, int unit) { return static_cast<int>(value * unit + (value < 0 ? -.5f : .5f)); }

static inline int floor_pixel(float value)
{
    const int whole = static_cast<int>(value);
    return whole - (whole > value);
}

static inline int ceil_pixel(float value)
{
    const int whole = static_cast<int>(value);
    return whole + (whole < value);
}

constexpr unsigned CHANNEL_BITS = 10;
constexpr unsigned CHANNEL_MASK = (1U << CHANNEL_BITS) - 1;

static inline uint32_t pack_color(Color color)
{
    const auto channel = [](float value) { return static_cast<uint32_t>(clamp(value, 0, CHANNEL_MASK) + .5f); };
    return channel(color.r) | (channel(color.g) << CHANNEL_BITS) | (channel(color.b) << (CHANNEL_BITS * 2));
}

static inline RasterColor unpack_color(uint32_t rgb)
{
    return {rgb & CHANNEL_MASK, (rgb >> CHANNEL_BITS) & CHANNEL_MASK, rgb >> (CHANNEL_BITS * 2)};
}

static bool clip_primitive(PixelBox &box, uint8_t &flags, const Filament &r)
{
    const bool home = r.sculpture && r.home_shade;
    if (r.sculpture) flags |= Sculpture;
    if (home) flags |= HomeClip;
    const int radius = home ? HOME_OUTER : RCLIP;
    const int origin_y = home ? HOME_Y : C;
    box.left = std::max<int>(box.left, C - radius);
    box.right = std::min<int>(box.right, C + radius - 1);
    box.top = std::max<int>(box.top, origin_y - radius);
    box.bottom = std::min<int>(box.bottom, home ? HOME_BOTTOM - 1 : origin_y + radius - 1);
    if (box.left > box.right || box.top > box.bottom) return false;

    const int nx = 2 * (std::clamp<int>(C, box.left, box.right) - C) + 1;
    const int ny = 2 * (std::clamp<int>(origin_y, box.top, box.bottom) - origin_y) + 1;
    return nx * nx + ny * ny < 4 * radius * radius;
}

static float primitive_shade(const Filament &r, Point center, uint8_t flags)
{
    if (!(flags & Sculpture)) return 1;
    const float x = center.x - C;
    float gain = 1;
    if (flags & HomeClip) {
        const float y = center.y - HOME_Y;
        gain = (1 - sstep(HOME_INNER * HOME_INNER, HOME_OUTER * HOME_OUTER, x * x + y * y)) *
               (1 - sstep(HOME_FADE_Y, HOME_BOTTOM, center.y));
    }
    if (r.whisper_shade && center.y > WHISPER_Y) {
        gain *= 1 - .78f * sstep(WHISPER_Y, WHISPER_FULL_Y, center.y) * (1 - sstep(68, 113, fabsf(x)));
    }
    if (r.vignette > .02f) {
        const float y = center.y - C;
        gain *= 1 - r.vignette * (1 - sstep(VIGNETTE_INNER2, VIGNETTE_OUTER2, x * x + y * y));
    }
    return gain;
}

static inline uint32_t tile_interval(int left, int right) { return ((1U << (right - left + 1)) - 1) << left; }

struct RasterTarget {
    uint16_t *pixels;
    int y0, y1;
    unsigned limit;
    uint32_t *static_tiles = nullptr;
    unsigned writes = 0;
    uint32_t tiles = 0;
    lv_area_t sculpture = EMPTY_DAMAGE, instruments = EMPTY_DAMAGE;

    unsigned remaining() const { return limit - writes; }
    uint16_t *at(int x, int y) const { return pixels + (y - y0) * W + x; }

    void record(unsigned before, const PixelBox &box, uint8_t flags)
    {
        if (writes == before || box.left > box.right || box.top > box.bottom) return;
        const uint32_t columns = tile_interval(box.left / TILE, box.right / TILE);
        if (static_tiles) {
            for (int row = box.top / TILE; row <= box.bottom / TILE; ++row) static_tiles[row] |= columns;
        } else {
            tiles |= columns;
            lv_area_t &damage = (flags & Sculpture) ? sculpture : instruments;
            extend_area(damage, box.left, box.top, box.right, box.bottom);
        }
    }
};

struct PixelSpan {
    int lo = W, hi = -1;
};

static inline PixelSpan row_span(int y, int lo, int hi, bool home)
{
    const int hw = home ? scratch.home_hw[y - (HOME_Y - HOME_OUTER)] : scratch.span_hw[y];
    return {std::max(lo, C - hw), std::min(hi, C + hw - 1)};
}

static inline __attribute__((always_inline)) unsigned add_pixel_fast(uint16_t &pixel, unsigned r, unsigned g, unsigned b)
{
    const unsigned old = pixel;
    const unsigned next = (std::min(31U, (old >> 11) + r) << 11) |
                          (std::min(63U, ((old >> 5) & 63) + g) << 5) |
                           std::min(31U, (old & 31) + b);
    if (next == old) return 0;
    pixel = static_cast<uint16_t>(next);
    return 1;
}

static IRAM_ATTR NOINLINE_ATTR unsigned paint_sprite_core(uint16_t *pixel, const int8_t *alpha_row, unsigned count,
                                                         int dx, int bias, RasterColor color)
{
    unsigned writes = 0;
    for (unsigned i = 0; i < count; ++i, dx += 2) {
        const int alpha = std::min(ALPHA_ONE, alpha_row[std::abs(dx)] * 8 + bias);
        if (alpha > 0) {
            writes += add_pixel_fast(pixel[i], color.r * alpha >> 11, color.g * alpha >> 10, color.b * alpha >> 11);
        }
    }
    return writes;
}

static inline __attribute__((always_inline)) unsigned disc_falloff(unsigned dist2, unsigned inv_radius2)
{
    const unsigned normalized = (dist2 * inv_radius2) >> 13;
    const unsigned index = std::min<unsigned>(LOOKUP_SIZE - 2, normalized >> 8);
    const unsigned fraction = std::min<unsigned>(255, normalized - (index << 8));
    const unsigned a = scratch.sqrt_lut[index], b = scratch.sqrt_lut[index + 1];
    return ALPHA_ONE - a - (((b - a) * fraction + 128) >> 8);
}

static IRAM_ATTR NOINLINE_ATTR unsigned paint_flare_2x2(uint16_t *top, const DiscCmd &cmd, const PixelSpan &upper,
                                                       const PixelSpan &lower, int x0, int x1, int y, RasterColor color)
{
    const int dy = y * DISC_UNIT + DISC_UNIT - cmd.y;
    const unsigned dy2 = dy * dy;
    const unsigned dither_row = ((static_cast<unsigned>(y) >> 1) & 3) << 2;
    int dx = x0 * DISC_UNIT + DISC_UNIT - cmd.x;
    unsigned writes = 0;
    for (int x = x0; x <= x1; x += 2, dx += 2 * DISC_UNIT) {
        const unsigned dist2 = dx * dx + dy2;
        if (dist2 >= cmd.radius2) continue;
        const unsigned f = disc_falloff(dist2, cmd.inv_radius2);
        const unsigned a = (f * f * f + 32768) >> 16;
        const unsigned d = BAYER[dither_row | ((static_cast<unsigned>(x) >> 1) & 3)];
        const unsigned r = ((color.r * a >> 8) + (d >> 1)) >> 3;
        const unsigned g = ((color.g * a >> 8) + (d >> 2)) >> 2;
        const unsigned b = ((color.b * a >> 8) + (d >> 1)) >> 3;
        if (!(r | g | b)) continue;
        if (x >= upper.lo && x <= upper.hi) writes += add_pixel_fast(top[x], r, g, b);
        if (x + 1 >= upper.lo && x < upper.hi) writes += add_pixel_fast(top[x + 1], r, g, b);
        if (x >= lower.lo && x <= lower.hi) writes += add_pixel_fast(top[W + x], r, g, b);
        if (x + 1 >= lower.lo && x < lower.hi) writes += add_pixel_fast(top[W + x + 1], r, g, b);
    }
    return writes;
}

template <bool Halo, bool Vertical>
static NOINLINE_ATTR void paint_line_impl(const LineCmd &cmd, RasterTarget &target)
{
    constexpr int line_shift = 12;
    static_assert(LINE_UNIT == (1 << line_shift));
    unsigned remaining = target.remaining();
    if (!remaining) return;
    const bool home = cmd.flags & HomeClip;
    const int radius = home ? HOME_OUTER : RCLIP;
    const int center_y = home ? HOME_Y : C;
    const int y0 = std::max(target.y0, center_y - radius);
    const int y1 = std::min(target.y1, home ? HOME_BOTTOM - 1 : center_y + radius - 1);
    if (y0 > y1) return;

    const int slope = cmd.slope;
    const int reach = Halo ? cmd.halo_reach : cmd.core_reach;
    int first = std::max<int>(cmd.first, Vertical ? y0 : C - radius);
    int last = std::min<int>(cmd.last, Vertical ? y1 : C + radius - 1);
    if (!Vertical && slope) {
        const int a = static_cast<int>((y0 * LINE_UNIT - reach - cmd.center) * cmd.inv_slope) + cmd.first;
        const int b = static_cast<int>((y1 * LINE_UNIT + reach - cmd.center) * cmd.inv_slope) + cmd.first;
        first = std::max(first, std::min(a, b) - 1);
        last = std::min(last, std::max(a, b) + 1);
    }
    if (first > last) return;
    const int delta = first - cmd.first;
    int center = cmd.center + slope * delta;
    const RasterColor a = unpack_color(cmd.first_color), b = unpack_color(cmd.last_color);
    const int dr = (static_cast<int>(b.r) - static_cast<int>(a.r)) * cmd.color_recip;
    const int dg = (static_cast<int>(b.g) - static_cast<int>(a.g)) * cmd.color_recip;
    const int db = (static_cast<int>(b.b) - static_cast<int>(a.b)) * cmd.color_recip;
    int r = static_cast<int>(a.r << 16) + dr * delta;
    int g = static_cast<int>(a.g << 16) + dg * delta;
    int blue = static_cast<int>(a.b << 16) + db * delta;
    const unsigned before = target.writes, budget = remaining;
    const int cosine = cmd.cosine, width = cmd.core_width;
    const int halo_inv = Halo ? cmd.halo_inv : 0, halo_alpha = Halo ? cmd.halo_alpha : 0;
    int minor_min = W, minor_max = -1, major_min = W, major_max = -1;
    for (int major = first; major <= last && remaining; ++major) {
        const int low = (center - reach + LINE_UNIT - 1) >> line_shift;
        const int high = (center + reach) >> line_shift;
        PixelSpan span;
        if constexpr (Vertical) {
            span = row_span(major, low, high, home);
        } else {
            // The circle is symmetric. Clip the column once rather than testing every pixel.
            const int hw = home ? scratch.home_hw[major - (C - HOME_OUTER)] : scratch.span_hw[major];
            span = {std::max({low, y0, center_y - hw}), std::min({high, y1, center_y + hw - 1})};
        }
        if (span.lo <= span.hi) {
            const unsigned count = std::min<unsigned>(span.hi - span.lo + 1, remaining);
            const unsigned r8 = static_cast<unsigned>(r + 32768) >> 16;
            const unsigned g8 = static_cast<unsigned>(g + 32768) >> 16;
            const unsigned b8 = static_cast<unsigned>(blue + 32768) >> 16;
            int offset = span.lo * LINE_UNIT - center;
            uint16_t *pixel = Vertical ? target.at(span.lo, major) : target.at(major, span.lo);
            constexpr int stride = Vertical ? 1 : W;
            unsigned written = 0;
            for (unsigned i = 0; i < count; ++i, pixel += stride, offset += LINE_UNIT) {
                const int distance = (std::abs(offset) * cosine) >> 16;
                if constexpr (Halo) {
                    const int f = ALPHA_ONE - ((distance * halo_inv) >> 8);
                    if (f <= 0) continue;
                    const unsigned alpha = (f * f * halo_alpha) >> 16;
                    const unsigned minor = span.lo + i;
                    const unsigned d = BAYER[Vertical ? ((major & 3) << 2) | (minor & 3)
                                                      : ((minor & 3) << 2) | (major & 3)];
                    written += add_pixel_fast(*pixel, ((r8 * alpha >> 8) + (d >> 1)) >> 3,
                                              ((g8 * alpha >> 8) + (d >> 2)) >> 2,
                                              ((b8 * alpha >> 8) + (d >> 1)) >> 3);
                } else {
                    const int alpha = std::min(ALPHA_ONE, width - distance);
                    if (alpha <= 0) continue;
                    written += add_pixel_fast(*pixel, r8 * alpha >> 11, g8 * alpha >> 10, b8 * alpha >> 11);
                }
            }
            if (written) {
                remaining -= written;
                minor_min = std::min(minor_min, span.lo);
                minor_max = std::max(minor_max, span.lo + static_cast<int>(count) - 1);
                major_min = std::min(major_min, major);
                major_max = major;
            }
        }
        center += slope;
        r += dr;
        g += dg;
        blue += db;
    }
    target.writes += budget - remaining;
    target.record(before, {static_cast<int16_t>(Vertical ? minor_min : major_min),
                           static_cast<int16_t>(Vertical ? minor_max : major_max),
                           static_cast<int16_t>(Vertical ? major_min : minor_min),
                           static_cast<int16_t>(Vertical ? major_max : minor_max)}, cmd.flags);
}

template <bool Halo = false>
static void paint_line(const LineCmd &cmd, RasterTarget &target)
{
    if (cmd.flags & Vertical)
        paint_line_impl<Halo, true>(cmd, target);
    else
        paint_line_impl<Halo, false>(cmd, target);
}

static unsigned paint_disc_row(uint16_t *pixel, const DiscCmd &cmd, RasterColor color, int x0, int y, unsigned count)
{
    const int dy = y * DISC_UNIT + DISC_UNIT / 2 - cmd.y;
    const unsigned dy2 = dy * dy;
    int dx = x0 * DISC_UNIT + DISC_UNIT / 2 - cmd.x;
    unsigned writes = 0;
    for (unsigned i = 0; i < count; ++i, dx += DISC_UNIT) {
        const unsigned dist2 = dx * dx + dy2;
        if (dist2 >= cmd.radius2) continue;
        const unsigned f = disc_falloff(dist2, cmd.inv_radius2);
        if (cmd.mode == DiscMode::Core) {
            const unsigned a = std::min<unsigned>(ALPHA_ONE, (f * cmd.radius_q8 + 128) >> 8);
            writes += add_pixel_fast(pixel[i], color.r * a >> 11, color.g * a >> 10, color.b * a >> 11);
        } else {
            const unsigned a = cmd.mode == DiscMode::Flare ? (f * f * f + 32768) >> 16 : (f * f + 128) >> 8;
            const unsigned d = BAYER[((y & 3) << 2) | ((x0 + i) & 3)];
            writes += add_pixel_fast(pixel[i], ((color.r * a >> 8) + (d >> 1)) >> 3,
                                     ((color.g * a >> 8) + (d >> 2)) >> 2,
                                     ((color.b * a >> 8) + (d >> 1)) >> 3);
        }
    }
    return writes;
}

static void paint_disc(const DiscCmd &cmd, RasterTarget &target)
{
    const int y0 = std::max<int>(target.y0, cmd.box.top);
    const int y1 = std::min<int>(target.y1, cmd.box.bottom);
    if (y0 > y1 || !target.remaining()) return;
    const bool home = cmd.flags & HomeClip;
    const unsigned before = target.writes;
    const RasterColor color = unpack_color(cmd.color);
    PixelBox damage{W, -1, W, -1};
    const auto note_row = [&](int lo, int hi, int top, int bottom, unsigned writes) {
        if (!writes) return;
        target.writes += writes;
        damage.left = std::min<int>(damage.left, lo);
        damage.right = std::max<int>(damage.right, hi);
        damage.top = std::min<int>(damage.top, top);
        damage.bottom = std::max<int>(damage.bottom, bottom);
    };

    if (cmd.mode == DiscMode::Flare && cmd.radius_q8 > 10 * ALPHA_ONE) {
        for (int y = y0 & ~1; y <= y1 && target.remaining() >= 4; y += 2) {
            const PixelSpan upper = y >= y0 ? row_span(y, cmd.box.left, cmd.box.right, home) : PixelSpan{};
            const PixelSpan lower = y < y1 ? row_span(y + 1, cmd.box.left, cmd.box.right, home) : PixelSpan{};
            const int lo = std::min(upper.lo, lower.lo) & ~1;
            const int hi = std::min<int>(std::max(upper.hi, lower.hi), lo + 2 * (target.remaining() / 4) - 1);
            if (lo > hi) continue;
            const unsigned writes = paint_flare_2x2(target.at(0, y), cmd, upper, lower, lo, hi, y, color);
            note_row(lo, hi, std::max(y, y0), std::min(y + 1, y1), writes);
        }
    } else if (cmd.mode >= DiscMode::Sprite3) {
        const unsigned sprite = static_cast<unsigned>(cmd.mode) - static_cast<unsigned>(DiscMode::Sprite3);
        const int size = SPRITE_SIZES[sprite];
        const int cx = (cmd.x + DISC_UNIT / 4) >> 4, cy = (cmd.y + DISC_UNIT / 4) >> 4;
        const int bias = cmd.radius_q8 - fixed(SPRITE_RADII[sprite], ALPHA_ONE);
        for (int y = y0; y <= y1 && target.remaining(); ++y) {
            const int dy = std::abs(2 * y + 1 - cy);
            if (dy >= size) continue;
            const PixelSpan span = row_span(y, std::max<int>(cmd.box.left, (cx - size + 1) >> 1),
                                            std::min<int>(cmd.box.right, (cx + size - 2) >> 1), home);
            if (span.lo > span.hi) continue;
            const unsigned count = std::min<unsigned>(span.hi - span.lo + 1, target.remaining());
            const auto *alpha = scratch.sprite_alpha + SPRITE_OFFSETS[sprite] + dy * size;
            const unsigned writes = paint_sprite_core(target.at(span.lo, y), alpha, count,
                                                       2 * span.lo + 1 - cx, bias, color);
            note_row(span.lo, span.lo + count - 1, y, y, writes);
        }
    } else {
        for (int y = y0; y <= y1 && target.remaining(); ++y) {
            const PixelSpan span = row_span(y, cmd.box.left, cmd.box.right, home);
            if (span.lo > span.hi) continue;
            const unsigned count = std::min<unsigned>(span.hi - span.lo + 1, target.remaining());
            const unsigned writes = paint_disc_row(target.at(span.lo, y), cmd, color, span.lo, y, count);
            note_row(span.lo, span.lo + count - 1, y, y, writes);
        }
    }
    target.record(before, damage, cmd.flags);
}

void Filament::queue_primitive(const PixelBox &box, uint16_t index, bool core, bool halo)
{
    const int first = box.top / BAND_H, last = box.bottom / BAND_H;
    first_band = std::min(first_band, first);
    last_band = std::max(last_band, last);
    links[index].last_band = last;
    if (core) {
        links[index].next = scratch.head[first];
        scratch.head[first] = index;
    }
    if (halo) {
        links[index].next_halo = halo_head[first];
        halo_head[first] = index;
    }
    for (int band = first; band <= last; ++band) {
        BandSpan &span = band_spans[band];
        span.left = std::min<int>(span.left, box.left);
        span.right = std::max<int>(span.right, box.right);
    }
}

void Filament::line(Point a, Point b, Color from, Color to, float w, float gain, float halo_radius)
{
    if (sculpture) {
        from = from * ink;
        to = to * ink;
    }
    const float energy = from.energy() + to.energy();
    if (energy < 4 || (!drawing_static && line_count == MAX_LINES)) return;

    const bool vertical = fabsf(b.y - a.y) > fabsf(b.x - a.x);
    if (vertical) {
        std::swap(a.x, a.y);
        std::swap(b.x, b.y);
    }
    if (b.x < a.x) {
        std::swap(a, b);
        std::swap(from, to);
    }
    const float dx = b.x - a.x, dy = b.y - a.y;
    if (dx < .01f) return;
    const int first = std::max(0, ceil_pixel(a.x - .5f));
    const int last = std::min(W - 1, ceil_pixel(b.x - .5f) - 1);
    if (first > last) return;
    const float inv = 1 / dx, slope = dy * inv;
    const float chord_length = length(dx, dy);
    const float cosine = dx / chord_length, inv_cosine = chord_length * inv;
    const float inner = w * .5f + .5f;
    const float strength = drawing_static ? 0 : gain * halo_gain;
    const bool halo = strength > .01f && energy * strength >= 18;
    const float reach = (halo ? maxf(inner, halo_radius) : inner) * inv_cosine;
    const int lo = floor_pixel(minf(a.y, b.y) - reach - 1);
    const int hi = ceil_pixel(maxf(a.y, b.y) + reach);

    PixelBox box{static_cast<int16_t>(vertical ? lo : first), static_cast<int16_t>(vertical ? hi : last),
                 static_cast<int16_t>(vertical ? first : lo), static_cast<int16_t>(vertical ? last : hi)};
    LineCmd cmd{};
    if (!clip_primitive(box, cmd.flags, *this)) return;
    Point midpoint = vertical ? Point{(a.y + b.y) * .5f, (a.x + b.x) * .5f}
                              : Point{(a.x + b.x) * .5f, (a.y + b.y) * .5f};
    if (cmd.flags & HomeClip) {
        midpoint.x = clamp(midpoint.x, box.left, box.right);
        midpoint.y = clamp(midpoint.y, box.top, box.bottom);
    }
    const float shade = primitive_shade(*this, midpoint, cmd.flags);
    if (energy * shade < 4) return;
    from = from * shade;
    to = to * shade;
    if (vertical) cmd.flags |= Vertical;
    cmd.first = vertical ? box.top : box.left;
    cmd.last = vertical ? box.bottom : box.right;
    const float first_offset = cmd.first + .5f - a.x;
    const float last_offset = cmd.last + .5f - a.x;
    cmd.first_color = pack_color(mix(from, to, first_offset * inv));
    cmd.last_color = pack_color(mix(from, to, last_offset * inv));
    const int span = cmd.last - cmd.first;
    if (span) cmd.color_recip = std::min(65535, (1 << 16) / span);
    cmd.center = fixed(a.y + slope * first_offset - .5f, LINE_UNIT);
    cmd.slope = fixed(slope, LINE_UNIT);
    cmd.inv_slope = !vertical && cmd.slope ? 1.0f / cmd.slope : 0;
    cmd.cosine = fixed(cosine, LINE_UNIT);
    cmd.core_width = fixed(inner, ALPHA_ONE);
    cmd.core_reach = ceil_pixel(inner * inv_cosine * LINE_UNIT);
    const bool queue_halo = halo && halo_gain >= MIN_HALO_GAIN;
    if (queue_halo) {
        cmd.halo_reach = ceil_pixel(halo_radius * inv_cosine * LINE_UNIT);
        cmd.halo_inv = fixed(1 / halo_radius, ALPHA_ONE);
        cmd.halo_alpha = fixed(strength, ALPHA_ONE);
    }
    if (drawing_static) {
        RasterTarget target{static_fb, 0, W - 1, PX_BUDGET - px, static_tiles};
        paint_line(cmd, target);
        px += target.writes;
        return;
    }
    const int major_count = cmd.last - cmd.first + 1;
    core_estimate += major_count * (2 * cmd.core_reach / LINE_UNIT + 1);
    lines[line_count] = cmd;
    queue_primitive(box, line_count++, true, queue_halo);
}

void Filament::disc(Point p, float radius, Color color, DiscMode mode)
{
    if (radius < .5f || color.energy() < 4) return;
    const bool halo = mode == DiscMode::Halo;
    if (!drawing_static && (disc_count == MAX_DISCS || (halo && halo_discs == MAX_HALO_DISCS))) return;

    DiscCmd cmd{};
    cmd.x = fixed(p.x, DISC_UNIT);
    cmd.y = fixed(p.y, DISC_UNIT);
    cmd.radius_q8 = fixed(radius, DISC_UNIT) * (ALPHA_ONE / DISC_UNIT);
    cmd.mode = mode;
    if (mode == DiscMode::Core && radius <= 3.5f) {
        cmd.mode = radius <= 1.5f ? DiscMode::Sprite3 : radius <= 2.5f ? DiscMode::Sprite5 :
                   radius <= 3.0f ? DiscMode::Sprite6 : DiscMode::Sprite7;
    } else {
        const unsigned r = fixed(radius, DISC_UNIT);
        cmd.radius2 = r * r;
        cmd.inv_radius2 = (DISC_NORMALIZE + cmd.radius2 / 2) / cmd.radius2;
    }
    cmd.box = {static_cast<int16_t>(floor_pixel(p.x - radius)), static_cast<int16_t>(ceil_pixel(p.x + radius)),
               static_cast<int16_t>(floor_pixel(p.y - radius)), static_cast<int16_t>(ceil_pixel(p.y + radius))};
    if (!clip_primitive(cmd.box, cmd.flags, *this)) return;
    const float shade = primitive_shade(*this, p, cmd.flags);
    if (color.energy() * shade < 4) return;
    cmd.color = pack_color(color * shade);
    if (drawing_static) {
        RasterTarget target{static_fb, 0, W - 1, PX_BUDGET - px, static_tiles};
        paint_disc(cmd, target);
        px += target.writes;
        return;
    }
    if (halo)
        ++halo_discs;
    else
        core_estimate += (cmd.box.right - cmd.box.left + 1) * (cmd.box.bottom - cmd.box.top + 1);
    discs[disc_count] = cmd;
    queue_primitive(cmd.box, MAX_LINES + disc_count++, !halo, halo);
}

void Filament::stamp(Point p, float core, float radius, Color color, float gain)
{
    if (sculpture) color = color * ink;
    if (color.energy() < 4) return;
    disc(p, core + .5f, color, DiscMode::Core);
    const float halo = drawing_static ? 1 : halo_gain;
    if (halo >= MIN_HALO_GAIN && color.energy() * gain * halo >= 9) {
        disc(p, radius * (.72f + .28f * halo), color * (gain * halo), DiscMode::Halo);
    }
}

void Filament::flare(Point p, float radius, Color color)
{
    // The heart and sub-structure cores are part of the sculpture even when optional halos are off.
    disc(p, radius, sculpture ? color * ink : color, DiscMode::Flare);
}

template <uint16_t BandLink::*Next>
static void advance_band_links(BandLink *links, uint16_t &active, uint16_t incoming, int band)
{
    uint16_t *tail = &active;
    while (*tail != END_LINK) {
        BandLink &link = links[*tail];
        if (link.last_band < band)
            *tail = link.*Next;
        else
            tail = &(link.*Next);
    }
    *tail = incoming;
}

void Filament::sweep_bands(int64_t start_us)
{
    const int64_t halo_deadline = start_us + RENDER_TARGET_US - HALO_RESERVE_US;
    // The estimate bounds core candidates before clipping and RGB565 quantization. Reserve their
    // writes globally so optional effects at the top cannot consume the budget for lower bands.
    unsigned halo_left = PX_BUDGET - std::min<unsigned>(PX_BUDGET, px + core_estimate);
    const int start_band = std::min(first_band, previous_first_band);
    const int end_band = std::max(last_band, previous_last_band);
    previous_first_band = BAND_COUNT;
    previous_last_band = -1;
    uint16_t active = END_LINK, active_halo = END_LINK;
    for (int band = start_band; band <= end_band; ++band) {
        // Keep surviving commands on the sweep list, then splice this band's start bucket.
        advance_band_links<&BandLink::next>(links, active, scratch.head[band], band);
        if (halo_left && (active_halo != END_LINK || halo_head[band] != END_LINK)) {
            advance_band_links<&BandLink::next_halo>(links, active_halo, halo_head[band], band);
        }

        const int y0 = band * BAND_H, height = std::min(BAND_H, W - y0);
        const uint32_t cached = static_tiles[y0 / TILE];
        uint32_t copied = 0;
        const bool draw_halo = halo_left && active_halo != END_LINK;
        if ((active != END_LINK || draw_halo) && px < PX_BUDGET) {
            const BandSpan &span = band_spans[band];
            const int left = span.left / TILE, right = span.right / TILE;
            const int x0 = left * TILE;
            const int bytes = (std::min(W, (right + 1) * TILE) - x0) * sizeof(*fb);
            const bool underlay = (cached & tile_interval(left, right)) != 0;
            for (int row = 0; row < height; ++row) {
                uint16_t *dst = scratch.pixels + row * W + x0;
                if (underlay)
                    std::memcpy(dst, static_fb + (y0 + row) * W + x0, bytes);
                else
                    std::memset(dst, 0, bytes);
            }

            RasterTarget target{scratch.pixels, y0, y0 + height - 1, PX_BUDGET - px};
            for (uint16_t i = active; i != END_LINK; i = links[i].next) {
                if (i < MAX_LINES)
                    paint_line(lines[i], target);
                else
                    paint_disc(discs[i - MAX_LINES], target);
            }

            if (draw_halo && esp_timer_get_time() < halo_deadline) {
                const unsigned core_writes = target.writes;
                target.limit = std::min(target.limit, core_writes + halo_left);
                for (uint16_t i = active_halo; i != END_LINK; i = links[i].next_halo) {
                    if (i < MAX_LINES)
                        paint_line<true>(lines[i], target);
                    else
                        paint_disc(discs[i - MAX_LINES], target);
                }
                halo_left -= target.writes - core_writes;
            } else if (draw_halo) {
                halo_left = 0;
            }

            px += target.writes;
            cur_dyn_tiles[band] = target.tiles;
            if (target.tiles) {
                previous_first_band = std::min(previous_first_band, band);
                previous_last_band = band;
                const int lo = __builtin_ctz(target.tiles), hi = 31 - __builtin_clz(target.tiles);
                copied = tile_interval(lo, hi);
                const int x = lo * TILE;
                const int width = (std::min(W, (hi + 1) * TILE) - x) * sizeof(*fb);
                for (int row = 0; row < height; ++row) {
                    std::memcpy(fb + (y0 + row) * W + x, scratch.pixels + row * W + x, width);
                }
                const auto &s = target.sculpture;
                const auto &i = target.instruments;
                extend_area(cur_sculpture, s.x1, s.y1, s.x2, s.y2);
                extend_area(cur_instruments, i.x1, i.y1, i.x2, i.y2);
            }
        }
        const uint32_t restore = prev_dyn_tiles[band] & ~copied;
        transfer_tile_runs(fb, static_fb, y0, y0 + height, restore & cached);
        transfer_tile_runs(fb, nullptr, y0, y0 + height, restore & ~cached);
    }
}

Point hold(Point p, float limit)
{
    const float x = p.x - C, y = p.y - C, r2 = x * x + y * y;
    if (r2 <= limit * limit) return p;
    const float q = limit / sqrtf(r2);
    return {C + x * q, C + y * q};
}
float depth_at(float z) { return clamp((z + 115) / 230); }

void Filament::draw_arc(const Arc &a, int index)
{
    if (a.a < .02f) return;
    const bool dashed = a.dash > .02f;
    const float sweep = fabsf(a.span) / TAU;
    const int steps = dashed ? std::max(4, static_cast<int>(lroundf(DK[index] * 2 * sweep)))
                             : std::max(6, static_cast<int>(ceilf(sweep * CIRCLE_STEPS)));
    const Color color = mix(palette.a, palette.b, a.mix);
    const float ctx = fast_cosf(a.tx), stx = fast_sinf(a.tx), ctz = fast_cosf(a.tz), stz = fast_sinf(a.tz);
    const float halo = dashed || a.amp > .05f ? 0 : .15f;
    const float da = a.span / steps, cs = fast_cosf(da), sn = fast_sinf(da);
    float ca = fast_cosf(a.ph), sa = fast_sinf(a.ph);
    Point last{};
    float last_alpha = 0;
    for (int i = 0; i <= steps; ++i) {
        const float u = static_cast<float>(i) / steps;
        const float radius = a.r + (a.amp > .05f ? a.amp * fast_sinf(WK[index] * (a.ph + i * da) + a.wph) : 0);
        const float x = radius * ca, y = radius * sa * ctx, z = radius * sa * stx + a.cz;
        const Point p = hold(project(x * ctz - y * stz + a.cx, x * stz + y * ctz + a.cy, z, a.rim), 168.5f);
        const float head = minf(1, a.head);
        const float alpha = a.a * (1 - head + head * (.06f + .94f * u * u)) * (.3f + .7f * depth_at(z));
        if (i > 0) {
            const float m = dashed && !(i & 1) ? 1 - a.dash : 1;
            line(last, p, color * (last_alpha * m), color * (alpha * m), a.w, halo, 3);
        }
        last = p;
        last_alpha = alpha;
        const float next = ca * cs - sa * sn;
        sa = sa * cs + ca * sn;
        ca = next;
    }
    if (a.head > .05f) {
        const float q = minf(1.4f, a.a * a.head) * (last_alpha / maxf(.02f, a.a) + .3f);
        stamp(hold(last, 164.5f), 2.2f, 7, palette.hot * q, .34f);
    }
}

void Filament::draw_frame()
{
    const Frame &fr = A.frame;
    if (fr.a < .02f) return;
    const Color color = palette.a * fr.a;
    auto point = [&](float x, float y) {
        X = x;
        Y = y;
        Z = 0;
        rX(fr.rx);
        rY(fr.ry);
        return hold(project(X, Y, Z), 167);
    };
    constexpr int signs[][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
    Point corners[std::size(signs)];
    constexpr int bracket = 20;
    for (unsigned i = 0; i < std::size(corners); ++i) {
        const int sx = signs[i][0], sy = signs[i][1];
        const Point p = point(sx * fr.hw, sy * fr.hh);
        corners[i] = p;
        line(p, point(sx * (fr.hw - bracket), sy * fr.hh), color, color * .15f, 2, .14f, 3);
        line(p, point(sx * fr.hw, sy * (fr.hh - bracket)), color, color * .15f, 2, .14f, 3);
    }
    for (unsigned i = 0; i < std::size(corners); ++i) {
        line(corners[i], corners[(i + 1) % std::size(corners)], color * .2f, color * .2f, 1.1f);
    }
}

void Filament::draw_thread()
{
    if (ink < .015f) return;
    const Color hot = palette.hot, base = palette.a, deep = palette.deep;
    for (int i = 0; i < N; ++i) {
        const Point p = project(nx[i], ny[i], nz[i]);
        trail2[i] = tele[i] ? p : trail1[i];
        trail1[i] = tele[i] ? p : projected[i];
        tele[i] = false;
        projected[i] = p;
        scale[i] = CAM / (CAM - nz[i]) * projection_scale;
        const float df = depth[i] = depth_at(nz[i]);
        const float gain = br[i] * (.36f + .64f * df * df);
        drawn_color[i] = mix(mix(deep, bead_color[i], .3f + .7f * df), hot, ht[i] * .85f) * gain;
    }
    const Core &core = A.core;
    const Point heart = project(core.x, core.y, core.z);
    const float core_scale = CAM / (CAM - core.z) * projection_scale;
    const float radius = maxf(3, minf(44, minf(core.r * core_scale, 171 - length(heart.x - C, heart.y - C))));
    if (core.i > .02f) {
        stamp(heart, 1.6f + minf(2, core.r * core_scale * .043f), radius * .36f, hot * minf(1.45f, core.i), .35f);
        flare(heart, radius, mix(base, hot, .55f) * (minf(1.6f, core.i) * .62f));
    }
    for (int i = 0; i < N; ++i) {
        if (br[i] < .02f) continue;
        const float df = depth[i], r = sz[i] * (.9f + 1.5f * df) * scale[i];
        const float soften = clamp(1 - df / .3f);
        stamp(projected[i], r * (1 - .6f * soften), r * 1.5f + 2.6f + 1.6f * soften, drawn_color[i],
              .31f + .18f * soften);
    }

    for (int i = 0; i < NARC; ++i)
        draw_arc(A.arc[i], i);
    draw_frame();
    for (const Beam &b : A.beam) {
        if (b.a < .02f) continue;
        const Color color = mix(base, hot, .45f) * b.a;
        line(hold(project(b.x0, b.y0, b.z0), 166), hold(project(b.x1, b.y1, b.z1), 166), color, color, 1.7f, .2f, 3.6f);
    }
    for (int i = 0; i < N; ++i) {
        const int j = (i + 1) % N;
        const Point a = projected[i], b = projected[j];
        const float len = length(b.x - a.x, b.y - a.y);
        const float stretch = clamp(1.7f - len / S.stretch);
        const float alpha = seg[i] * stretch;
        if (alpha < .02f) continue;
        const float w = S.tw * (.5f + .5f * stretch), halo = stretch > .6f ? .17f * stretch : 0;
        const Color ca = drawn_color[i] * alpha, cb = drawn_color[j] * alpha;
        if (S.curve <= .06f || len <= 26) {
            line(a, b, ca, cb, w, halo, 3.3f);
            continue;
        }
        const int prev = (i + N - 1) % N, next = (j + 1) % N;
        const float wa = clamp(seg[prev] * 2.5f) * S.curve * .5f;
        const float wb = clamp(seg[j] * 2.5f) * S.curve * .5f;
        Point ma{(b.x - projected[prev].x) * wa, (b.y - projected[prev].y) * wa};
        Point mb{(projected[next].x - a.x) * wb, (projected[next].y - a.y) * wb};
        const float limit = len * .8f;
        for (Point *m : {&ma, &mb}) {
            const float r2 = m->x * m->x + m->y * m->y;
            if (r2 > limit * limit) {
                const float f = limit / sqrtf(r2);
                m->x *= f;
                m->y *= f;
            }
        }
        // The Hermite basis at u = .5 is (.5, .125, .5, -.125).
        const Point mid{.5f * (a.x + b.x) + .125f * (ma.x - mb.x),
                        .5f * (a.y + b.y) + .125f * (ma.y - mb.y)};
        const Color color = mix(ca, cb, .5f);
        line(a, mid, ca, color, w, halo, 3.3f);
        line(mid, b, color, cb, w, halo, 3.3f);
    }
    for (unsigned k = 0; k < edge_count; ++k) {
        const Edge &e = edges[k];
        const float strength = (e.from & 1) ? e.alpha * secondary_detail : e.alpha;
        if (strength < .02f) continue;
        const Point a = projected[e.from], b = projected[e.to];
        const float stretch = clamp(1.7f - length(b.x - a.x, b.y - a.y) / S.stretch);
        const float alpha = stretch * strength;
        if (alpha < .02f) continue;
        line(a, b, drawn_color[e.from] * alpha, drawn_color[e.to] * alpha, .7f + .5f * stretch);
    }
    for (int j = 0; j < NRAY; ++j) {
        const Ray &r = rA[j];
        if (r.a < .03f) continue;
        const float a = S.rayRot + TAU * j / NRAY, x = fast_cosf(a), y = fast_sinf(a);
        Point p = hold({heart.x + x * r.r0, heart.y + y * r.r0}, 168);
        Point q = hold({heart.x + x * r.r1, heart.y + y * r.r1}, 168);
        line(p, q, hot * r.a, base * (r.a * .1f), 1.6f);
    }
    for (int i = 0; i < N; ++i) {
        const Point p = projected[i], prev = trail1[i];
        const float spoke = spk[i] * secondary_detail;
        if (spoke >= .03f) {
            line(heart, p, hot * (spoke * minf(1, br[i]) * .75f), drawn_color[i] * (spoke * .4f), 1.1f);
        }
        const float speed = length(p.x - prev.x, p.y - prev.y);
        if (speed < 1.3f) continue;
        const Color tail = drawn_color[i] * (clamp((speed - 1.3f) / 9) * .7f);
        line(trail2[i], prev, {}, tail * .42f, 1.15f);
        line(prev, p, tail * .42f, tail, 1.15f);
    }
    for (const Glint &g : A.gl) {
        if (g.i < .03f) continue;
        const Point p = project(g.x, g.y, g.z);
        const float q = minf(1.5f, g.i), r = g.r * CAM / (CAM - g.z) * projection_scale;
        flare(p, r, mix(base, hot, .3f) * (q * .5f));
        stamp(p, 1 + r * .05f, r * .4f, hot * (q * .7f), .5f);
    }
    const float streak = minf(1.3f, core.streak);
    if (core.i > .02f && streak > .04f) {
        const float extent = radius * 1.2f + 70 * streak, dy = heart.y - C;
        const float chord = sqrtf(maxf(0, 168 * 168 - dy * dy));
        const float left = clamp(heart.x - (C - chord), 0, extent);
        const float right = clamp(C + chord - heart.x, 0, extent);
        const Color c = hot * (minf(1, core.i) * streak);
        line({heart.x - left, heart.y}, heart, {}, c, 1.6f, .18f, 3.4f);
        line(heart, {heart.x + right, heart.y}, c, {}, 1.6f, .18f, 3.4f);
    }
    const int frame = static_cast<int>(S.t * 30);
    for (unsigned i = 0; i < spark_count; ++i) {
        const Spark &s = sparks[i];
        const Point p = projected[s.from], q = projected[s.to];
        const float dx = q.x - p.x, dy = q.y - p.y;
        const float d1 = (h2(s.seed, frame) - .5f) * .36f, d2 = (h2(s.seed + 9, frame) - .5f) * .36f;
        const Point a = hold({p.x + dx * .33f - dy * d1, p.y + dy * .33f + dx * d1}, 168);
        const Point b = hold({p.x + dx * .66f - dy * d2, p.y + dy * .66f + dx * d2}, 168);
        const Color c = hot * (powf(s.life / s.duration, .7f) * .85f);
        line(p, a, c, c, 1.25f);
        line(a, b, c, c, 1.25f);
        line(b, q, c, c, 1.25f);
    }
}

void Filament::rim_arc(float radius, float from, float to, Color color, float a, float w, float b)
{
    if (fabsf(to - from) < .15f) return;
    const float degrees_per_step = drawing_static ? 3.2f : 360.0f / CIRCLE_STEPS;
    const int steps = std::max(2, static_cast<int>(ceilf(fabsf(to - from) / degrees_per_step)));
    const float delta = deg(to - from) / steps, c = fast_cosf(delta), s = fast_sinf(delta);
    Point p = xy(radius, deg(from));
    Color previous = color * a;
    for (int i = 1; i <= steps; ++i) {
        const float x = p.x - C, y = p.y - C;
        const Point q{C + x * c - y * s, C + x * s + y * c};
        const Color next = color * lerp(a, b, static_cast<float>(i) / steps);
        line(p, q, previous, next, w);
        p = q;
        previous = next;
    }
}

void Filament::tick(float r0, float r1, float angle, Color color, float gain, float w)
{
    const float a = deg(angle), c = fast_cosf(a), s = fast_sinf(a);
    const Color ink = color * gain;
    line({C + c * r0, C + s * r0}, {C + c * r1, C + s * r1}, ink, ink, w);
}

void Filament::aperture(float radius, Color color, float gain)
{
    for (int i = 0; i < 4; ++i) {
        const int a = 45 + i * 90;
        rim_arc(radius, a - 19, a + 19, color, gain, .85f);
        tick(radius - 5, radius + 1, a, color, gain * 1.35f);
    }
}

void Filament::draw_gauge(float radius, ArcGauge gauge, Color color, float value)
{
    const float q = clamp((value - gauge.min) / (ARC_GAUGE_MAX - gauge.min));
    const float angle = lerp(gauge.start, gauge.end, q);
    rim_arc(radius, gauge.start, gauge.end, color, .31f, 1.8f);
    rim_arc(radius, gauge.start, angle, color, .48f, 2.1f, .94f);
    rim_arc(radius + 5, gauge.start, gauge.end, color, .13f, .8f);
    for (int i = 0; i <= 10; ++i) {
        const float p = i * .1f;
        tick(radius + 8, radius + (i % 5 == 0 ? 16 : 12), lerp(gauge.start, gauge.end, p), color, p <= q ? .68f : .33f);
    }
    stamp(xy(radius, deg(angle)), 2.1f, 5.1f, (q > 0 ? WHITE : color) * .86f, .22f);
    tick(radius - 6, radius + 6, angle, color, .83f, 1.2f);
}

void Filament::draw_button(const ArcButtonMark &mark)
{
    const float x = mark.x, y = mark.y, w = mark.width;
    const Color c = rgb(mark.color);
    const float a = mark.enabled ? .84f : .29f;
    switch (mark.shape) {
    case ArcMark::None:
        return;
    case ArcMark::Endpoint:
        line({x - 9, y + 10}, {x + 9, y + 10}, c * .37f, c * .37f, .8f);
        return;
    case ArcMark::Bracket: {
        const float dx = w / 2 - 7, dy = 19;
        for (const int sx : {-1, 1}) {
            for (const int sy : {-1, 1}) {
                const Point corner{x + sx * dx, y + sy * dy};
                line({corner.x, y + sy * (dy - 7)}, corner, c * .42f, c * (a * .79f), .9f);
                line(corner, {x + sx * (dx - 13), corner.y}, c * (a * .79f), c * .32f, .94f);
            }
        }
        return;
    }
    default:
        break;
    }
    const bool dock = mark.shape == ArcMark::Dock;
    const float side = y >= C ? 1 : -1;
    const float arc_y = y + side * (dock ? 19 : 17);
    const float bend = dock && x != C ? 5 : 3.5f, dx = w / 2 - 9;
    const float strength = mark.shape == ArcMark::Overlay ? 1 : .81f;
    const float rise = dock && x != C ? (x < C ? -.22f : .22f) : 0;
    for (const int dir : {-1, 1}) {
        const Point edge{x + dir * dx, arc_y + dir * rise * dx};
        const Point near{x + dir * dx * .62f, arc_y + dir * rise * dx * .62f + side * bend * .67f};
        line(edge, near, c * .28f, c * (a * strength), 1.15f);
        line(near, {x, arc_y + side * bend}, c * (a * strength), c * (a * .35f), 1.1f);
        line(edge, {edge.x - dir * 4, edge.y - side * 6}, c * (a * strength), c * .25f, .95f);
    }
}

Color battery_color(const arc_telemetry_t &s)
{
    if (!s.battery_ready) return STEEL;
    const bool powered = s.usb_mounted || battery_charging(s);
    if (s.battery_percent < 15 && !powered) return RED;
    return powered ? CYAN : GOLD;
}

void Filament::draw_static_instruments(const ArcGfxFrame &frame, const arc_telemetry_t &s)
{
    const Color accent = rgb(instrument_accent(frame));
    if (view == ArcView::Details) {
        const Color health[] = {
            s.wifi_state == ARC_WIFI_CONNECTED    ? MINT
            : s.wifi_state == ARC_WIFI_FAILED     ? RED
            : s.wifi_state == ARC_WIFI_CONNECTING ? CYAN
                                                  : STEEL,
            s.wg_state == ARC_WG_FAILED ? RED
            : s.wg_state == ARC_WG_DOWN ? STEEL
                                        : CYAN,
            s.usb_mounted ? Color{60, 227, 127} : STEEL,
            s.ble_state == ARC_BLE_CONNECTED ? BLUE
            : s.ble_state == ARC_BLE_OFF     ? STEEL
                                             : CYAN,
            s.voice_state == ARC_VOICE_ERROR  ? RED
            : s.voice_muted || s.voice_paused ? VIOLET
            : arc_voice_is_live(&s)           ? Color{112, 165, 251}
                                              : STEEL,
            battery_color(s),
        };
        for (unsigned i = 0; i < std::size(health); ++i) {
            const float a = -120 + static_cast<int>(i) * 60;
            const Color c = health[i];
            const bool quiet = c.r == STEEL.r && c.g == STEEL.g && c.b == STEEL.b;
            rim_arc(168, a + 3, a + 57, c, quiet ? .34f : .57f, 1.35f);
            rim_arc(164, a + 11, a + 49, c, quiet ? .12f : .18f, .74f);
            tick(160, 168, a + 30, c, quiet ? .53f : .82f, 1);
        }
        for (int i = 0; i < ARC_GFX_TELEMETRY_ROWS; ++i) {
            const int y = arc_gfx_telemetry_row_y(i);
            const float x = C - arc_gfx_chord_width(y, ARC_GFX_TELEMETRY_ROW_H, ARC_GFX_TELEMETRY_RADIUS) * .5f + 8;
            line({x, float(y + 9)}, {W - x, float(y + 9)}, STEEL * .17f, STEEL * .17f, .65f);
        }
        constexpr unsigned dot_rows[] = {0, 1, 2, 2, 4, 5};
        for (unsigned i = 0; i < std::size(health); ++i) {
            stamp({i == 3 ? 151.0f : 144.0f, float(arc_gfx_telemetry_row_y(dot_rows[i]))}, 1.4f, 4.4f, health[i] * .86f,
                  .22f);
        }
    } else if (view == ArcView::Controls) {
        for (int i = 0; i < 4; ++i)
            rim_arc(167, i * 90 + 6, i * 90 + 84, STEEL, .26f, 1);
        rim_arc(155, 251, 289, CYAN, .43f, 1.15f);
        aperture(68, BLUE, .14f);
        line({166, 65}, {194, 65}, CYAN * .28f, CYAN * .28f, .8f);
        draw_gauge(ARC_GFX_CONTROL_GAUGE_R, ARC_VOLUME_GAUGE, CYAN, frame.prefs.volume);
        draw_gauge(ARC_GFX_CONTROL_GAUGE_R, ARC_BRIGHTNESS_GAUGE, GOLD, frame.prefs.brightness);
    } else if (frame.overlay_remaining > 0) {
        aperture(159, accent, .37f);
        for (int i = 0; i < 4; ++i) {
            const int a = i * 90;
            rim_arc(120, a - 11, a + 11, accent, .31f, .85f);
            if (!(i & 1)) tick(108, 124, a, accent, .52f, 1);
        }
        for (int sign : {-1, 1}) {
            const float x = C + sign * 116, inner = C + sign * 104;
            line({x, 153}, {x, 206}, accent * .36f, accent * .36f, 1.02f);
            for (float y : {153.0f, 206.0f})
                line({x, y}, {inner, y}, accent * .35f, accent * .35f, .8f);
        }
        rim_arc(169, -90, 270, STEEL, .17f, 1.05f);
    } else if (view == ArcView::Overtake && frame.scene == ArcScene::Paired) {
        constexpr float dash_pitch = 360.0f / DK[1];
        for (int i = 0; i < DK[1]; ++i) {
            const float start = i * dash_pitch;
            rim_arc(168, start, start + dash_pitch * .5f, accent, .23f, 1.0f);
        }
    } else if (view == ArcView::Hud) {
        for (int i = 0; i < 48; ++i) {
            tick(i % 4 == 0 ? 162 : 165, 168, i * 7.5f, accent, i % 4 == 0 ? .37f : .16f, .9f);
        }
        for (int start : {6, 139, 216, 319})
            rim_arc(157, start, start + 35, accent, .12f, .9f, .42f);
        if (s.ota_active) {
            const float a = -90 + 360 * inp.ota;
            rim_arc(164, -90, 270, CYAN, .11f, 1.2f);
            rim_arc(164, -90, a, CYAN, .30f, 1.7f, .80f);
            tick(158, 167, a, WHITE, .80f, 1.2f);
            draw_gauge(143, {132, 48, 0}, CYAN, s.ota_percent);
        } else {
            const Color c = battery_color(s);
            if (!battery_charging(s)) draw_battery(s, false);
            constexpr int node_y = 72;
            line({128, node_y}, {232, node_y}, STEEL * .24f, STEEL * .24f, .8f);
            const Color nodes[] = {c, s.usb_mounted ? MINT : STEEL,
                                   s.wg_state == ARC_WG_UP       ? CYAN
                                   : s.wg_state == ARC_WG_FAILED ? RED
                                                                 : STEEL,
                                   s.voice_paused            ? VIOLET
                                   : arc_voice_can_start(&s) ? CYAN
                                                             : STEEL};
            for (unsigned i = 0; i < std::size(nodes); ++i) {
                stamp({141.0f + i * 26, node_y}, 1.2f, 4.2f, nodes[i] * .76f, .22f);
            }
        }
    }

    for (unsigned i = 0; i < frame.mark_count; ++i)
        draw_button(frame.marks[i]);
}

void Filament::draw_battery(const arc_telemetry_t &s, bool charging)
{
    const Color color = battery_color(s);
    const float fill = s.battery_ready ? s.battery_percent * .15f : 0;
    for (int i = 0; i < 15; ++i) {
        const float a = 231 + i * 5.25f, v = clamp(fill - i);
        const float f = charging ? maxf(0, fast_sinf(S.t * 6.6f - i * .52f)) : 0;
        const float pulse = .40f * maxf(v, .15f) * f * f * f * f * f * f;
        rim_arc(155, a, a + 3.75f, color, .19f + .60f * v + pulse, 2.1f);
    }
}

void Filament::draw_dynamic_instruments(const ArcGfxFrame &frame, const arc_telemetry_t &s)
{
    if (view == ArcView::Controls) {
        if (frame.volume_ripple > 0) {
            const float q = 1 - frame.volume_ripple;
            for (int i = 0; i < 3; ++i) {
                rim_arc(20 + q * 86 + i * 6, 151, 391, CYAN, frame.volume_ripple * (.34f - i * .075f), 1.1f);
            }
        }
    } else if (frame.overlay_remaining > 0) {
        const Color accent = rgb(instrument_accent(frame));
        const float a = -90 + 360 * frame.overlay_remaining;
        rim_arc(169, -90, a, accent, .42f, 1.55f, 1);
        tick(161, 170, a, WHITE, .95f, 1.4f);
    } else if (view == ArcView::Hud && !s.ota_active && battery_charging(s)) {
        draw_battery(s, true);
    }
    if (S.scene == ArcScene::Speaking && inp.mic > .08f && !s.voice_muted &&
        (view == ArcView::Voice || view == ArcView::Overtake)) {
        const bool overlay = frame.overlay_remaining > 0;
        const int arcs = secondary_detail == 0 ? 1 : overlay ? 2 : 3;
        for (int i = 0; i < arcs; ++i) {
            const float q = fmodf(S.t * 1.09f + i / 3.0f, 1), start = 22 + i * 115;
            const float detail = i == 0 ? 1 : secondary_detail;
            rim_arc(123 + q * 43, start, start + (overlay ? 242 : 308), CYAN,
                    fast_sinf(PI * q) * inp.mic * (overlay ? .37f : .58f) * detail, 1.38f);
        }
    }
    if (S.scene == ArcScene::Desktop && view == ArcView::Voice) {
        const float q = phaseAt(inp.errorAt, .88f);
        if (q < 1) {
            for (int i = 0; i < 12; ++i) {
                const float a = i * 30 + q * 17 + h2(i, 1) * 7, r = 92 + q * 60;
                line(xy(r, deg(a)), xy(r + 8, deg(a + h2(i, 0) * 7)), RED * ((1 - q) * .86f), RED * ((1 - q) * .25f),
                     1.55f);
            }
            rim_arc(166, 193 + q * 28, 310 + q * 28, RED, (1 - q) * .56f, 1.1f);
        }
    }
}

} // namespace filament

using namespace filament;

int arc_gfx_telemetry_row_y(unsigned index)
{
    return ARC_GFX_TELEMETRY_Y + static_cast<int>(index) * ARC_GFX_TELEMETRY_ROW_STEP;
}

int arc_gfx_chord_width(int center_y, int height, int radius)
{
    const int dy = std::abs(center_y - C) + (height + 1) / 2;
    return std::max(0, 2 * static_cast<int>(sqrtf(maxf(0, radius * radius - dy * dy))) - 4);
}

uint32_t arc_gfx_accent(ArcScene scene)
{
    switch (scene) {
    case ArcScene::Paired:
        return 0x00eba0;
    case ArcScene::Thinking:
        return 0x12d6ff;
    case ArcScene::Screenshot:
        return 0x28ffaa;
    case ArcScene::PowerShell:
        return 0xffa01e;
    case ArcScene::Click:
        return 0x6eebff;
    case ArcScene::Type:
        return 0x5ae1ff;
    case ArcScene::Shortcut:
        return 0x28d7ff;
    case ArcScene::Scroll:
        return 0x3ca0ff;
    case ArcScene::AppLaunch:
        return 0xffc850;
    case ArcScene::Speaking:
        return 0xffb222;
    case ArcScene::Fault:
        return RED_HEX;
    case ArcScene::Complete:
        return 0x1effaa;
    case ArcScene::Waiting:
    case ArcScene::Ignition:
        return GOLD_HEX;
    case ArcScene::Muted:
    case ArcScene::Switching:
        return VIOLET_HEX;
    case ArcScene::Wifi:
    case ArcScene::Dormant:
    case ArcScene::Waking:
    case ArcScene::Reconnecting:
        return BLUE_HEX;
    case ArcScene::Desktop:
        return MINT_HEX;
    default:
        return CYAN_HEX;
    }
}

ArcScene arc_gfx_scene(ArcView view, const arc_telemetry_t &s, int64_t now_ms)
{
    const bool fault = !s.provisioned || s.overtake_state == ARC_OVERTAKE_ERROR ||
                       s.wifi_state == ARC_WIFI_FAILED || s.wg_state == ARC_WG_FAILED ||
                       s.voice_state == ARC_VOICE_ERROR;
    if (s.ota_active) return view == ArcView::Overtake ? ArcScene::Fault : ArcScene::Ota;
    if (view == ArcView::Overtake) {
        if (fault || s.overtake_agent_status == ARC_AGENT_RETRYING || s.overtake_agent_status == ARC_AGENT_FAILED ||
            s.overtake_agent_status == ARC_AGENT_CANCELLED)
            return ArcScene::Fault;
        const int64_t hold_ms = s.overtake_tool_kind == ARC_TOOL_SCREENSHOT ? 1450 : ACTION_HOLD_MS;
        const bool recent = s.overtake_tool_kind != ARC_TOOL_NONE && s.overtake_call_seq &&
                            now_ms - s.overtake_call_finished_ms < hold_ms;
        const bool action = s.overtake_call_in_flight || recent;
        if (action) {
            switch (s.overtake_tool_kind) {
            case ARC_TOOL_SCREENSHOT:
                return ArcScene::Screenshot;
            case ARC_TOOL_POWERSHELL:
                return ArcScene::PowerShell;
            case ARC_TOOL_CLICK:
                return ArcScene::Click;
            case ARC_TOOL_TYPE:
                return ArcScene::Type;
            case ARC_TOOL_SHORTCUT:
                return ArcScene::Shortcut;
            case ARC_TOOL_SCROLL:
                return ArcScene::Scroll;
            case ARC_TOOL_LAUNCH:
                return ArcScene::AppLaunch;
            default:
                break;
            }
        }
        if (s.voice_state == ARC_VOICE_DESKTOP) return ArcScene::Desktop;
        if (arc_voice_is_speaking(&s)) return ArcScene::Speaking;
        if (arc_overtake_completion_is_fresh(&s, now_ms)) return ArcScene::Complete;
        if (action || s.overtake_agent_status == ARC_AGENT_THINKING || s.overtake_agent_status == ARC_AGENT_RUNNING) {
            return ArcScene::Thinking;
        }
        return ArcScene::Paired;
    }
    if (view == ArcView::Voice) {
        if (s.voice_state == ARC_VOICE_ERROR) return ArcScene::Fault;
        if (s.voice_muted) return ArcScene::Muted;
        switch (s.voice_state) {
        case ARC_VOICE_LISTENING:
            if (s.voice_turn == ARC_VOICE_TURN_HEARING) return ArcScene::UserSpeaking;
            if (s.voice_turn == ARC_VOICE_TURN_PROCESSING) return ArcScene::Thinking;
            return ArcScene::Listening;
        case ARC_VOICE_SPEAKING:
            return ArcScene::Speaking;
        case ARC_VOICE_SLEEPING:
        case ARC_VOICE_IDLE:
        case ARC_VOICE_OFF:
            return ArcScene::Dormant;
        case ARC_VOICE_RECONNECTING:
            return ArcScene::Reconnecting;
        case ARC_VOICE_WAKING:
            return s.voice_turn == ARC_VOICE_TURN_PROCESSING ? ArcScene::Thinking : ArcScene::Waking;
        case ARC_VOICE_SWITCHING:
            return ArcScene::Switching;
        case ARC_VOICE_DESKTOP:
            return ArcScene::Desktop;
        default:
            return ArcScene::Thinking;
        }
    }
    if (fault) return ArcScene::Fault;
    if (s.overtake_state == ARC_OVERTAKE_WAITING) return ArcScene::Waiting;
    if (s.overtake_state == ARC_OVERTAKE_LAUNCHING) return ArcScene::Ignition;
    if (s.wifi_state != ARC_WIFI_CONNECTED) return ArcScene::Wifi;
    if (s.wg_state != ARC_WG_UP) return ArcScene::Tunnel;
    return ArcScene::Ready;
}

bool arc_gfx_init(lv_image_dsc_t *out)
{
    if (!out) return false;
    constexpr size_t bytes = W * W * sizeof(uint16_t);
    if (!renderer) {
        void *storage = heap_caps_calloc(1, sizeof(Filament), ARC_PSRAM_CAPS);
        auto *fb = static_cast<uint16_t *>(heap_caps_calloc(1, bytes, ARC_PSRAM_CAPS));
        auto *static_fb = static_cast<uint16_t *>(heap_caps_calloc(1, bytes, ARC_PSRAM_CAPS));
        if (!storage || !fb || !static_fb) {
            heap_caps_free(storage);
            heap_caps_free(fb);
            heap_caps_free(static_fb);
            return false;
        }
        renderer = new (storage) Filament;
        renderer->fb = fb;
        renderer->static_fb = static_fb;
        renderer->init();
    }
    *out = {};
    out->header.magic = LV_IMAGE_HEADER_MAGIC;
    out->header.cf = LV_COLOR_FORMAT_RGB565;
    out->header.flags = LV_IMAGE_FLAGS_MODIFIABLE;
    out->header.w = out->header.h = W;
    out->header.stride = W * sizeof(uint16_t);
    out->data_size = bytes;
    out->data = reinterpret_cast<const uint8_t *>(renderer->fb);
    return true;
}

static uint32_t average_sample(uint32_t average, uint32_t sample)
{
    return average ? (average * 15 + sample) / 16 : sample;
}

static void update_detail_tier(Filament &r, int64_t now, bool waking)
{
    constexpr uint32_t slow_us = 17000, fast_us = 12000;
    constexpr int64_t slow_hold_us = 350000, fast_hold_us = 1500000;
    const bool ready = r.light_detail ? r.avg_us < fast_us : r.avg_us > slow_us;
    if (waking || !ready) {
        r.detail_since_us = 0;
    } else if (!r.detail_since_us) {
        r.detail_since_us = now;
    } else if (now - r.detail_since_us >= (r.light_detail ? fast_hold_us : slow_hold_us)) {
        r.light_detail = !r.light_detail;
        r.detail_since_us = 0;
    }
}

static void measure_minimum_fps(Filament &r, bool animated_view, bool waking, int64_t start, int64_t done)
{
    constexpr int64_t window_us = 1000000, warmup_us = 2 * window_us;
    if (!r.awake_since_us || waking) {
        r.awake_since_us = start;
        r.fps_window_us = 0;
    }
    if (!animated_view || start - r.awake_since_us < warmup_us) {
        r.fps_window_us = 0;
        return;
    }
    if (!r.fps_window_us) {
        r.fps_window_us = done;
        r.fps_window_frames = 0;
        return;
    }
    ++r.fps_window_frames;
    const int64_t elapsed = done - r.fps_window_us;
    if (elapsed < window_us) return;
    const auto fps = static_cast<uint32_t>((r.fps_window_frames * (10 * window_us) + elapsed / 2) / elapsed);
    if (fps < r.minimum_fps_x10) {
        r.minimum_fps_x10 = fps;
        min_fps_x10.store(fps, std::memory_order_relaxed);
    }
    r.fps_window_us = done;
    r.fps_window_frames = 0;
}

bool arc_gfx_render(const ArcGfxFrame &frame, const arc_telemetry_t &s, ArcGfxDamage *dirty_out)
{
    if (!renderer) return false;
    Filament &r = *renderer;
    const int64_t start = esp_timer_get_time();
    const int64_t interval = r.last_frame_us ? start - r.last_frame_us : 0;
    const float dt = interval > 0 ? clamp(interval * 1e-6f, .01f, .10f) : 1.0f / 30;
    constexpr int64_t fps_timeout_us = 1000000;
    r.frame_interval_us = interval > 0 && interval < fps_timeout_us
                              ? average_sample(r.frame_interval_us, static_cast<uint32_t>(interval))
                              : 0;
    r.last_frame_us = start;
    arc_voice_levels_t levels;
    arc_state_get_voice_levels(&levels);
    r.inp.x = s.overtake_target_x;
    r.inp.y = s.overtake_target_y;
    r.inp.dir = s.overtake_scroll_dir;
    r.inp.keys = s.overtake_key_count;
    r.inp.mic = s.voice_muted ? 0 : levels.mic_rms * AUDIO_LEVEL_SCALE;
    r.inp.ota = s.ota_percent * .01f;
    r.inp.ble = s.ble_state;
    r.inp.hotspot = s.ble_state == ARC_BLE_PAIRING || s.ble_state == ARC_BLE_CONNECTED;
    if (r.last_desktop_call != s.overtake_calls) {
        r.last_desktop_call = s.overtake_calls;
        if (s.overtake_calls) {
            if (s.overtake_last_ok)
                r.inp.ackAt = r.S.t;
            else
                r.inp.errorAt = r.S.t;
        }
    }
    const bool action = frame.scene >= ArcScene::Screenshot && frame.scene <= ArcScene::AppLaunch;
    const bool complete = frame.scene == ArcScene::Complete;
    const bool retrigger = (action && r.call_seq != s.overtake_call_seq) ||
                           (complete && r.completion_seq != s.overtake_completion_seq);
    if (action) r.call_seq = s.overtake_call_seq;
    if (complete) r.completion_seq = s.overtake_completion_seq;
    r.view = frame.view;
    r.select(frame.scene, retrigger);
    r.step(dt, levels);
    const int64_t step_done = esp_timer_get_time();

    r.home_shade = frame.view == ArcView::Hud;
    r.whisper_shade = frame.view == ArcView::Overtake && frame.overlay_remaining == 0;
    const float ink = frame.view == ArcView::Details    ? .025f
                      : frame.view == ArcView::Controls ? .15f
                      : frame.overlay_remaining > 0     ? .48f
                                                        : 1;
    const float projection = r.home_shade ? (s.ota_active ? .81f : frame.scene == ArcScene::Fault ? .66f : .72f) : 1;
    approach(r.ink, ink, follow(dt, 9.5f));
    approach(r.vignette, frame.overlay_remaining > 0 ? .66f : 0, follow(dt, 9.5f));
    approach(r.projection_scale, projection, follow(dt, 5.8f));
    approach(r.projection_bias, r.home_shade ? -10 : 0, follow(dt, 6.8f));
    r.begin_frame(frame, s);
    r.sculpture = false;
    r.draw_dynamic_instruments(frame, s);
    r.sculpture = true;
    r.draw_thread();
    const int64_t collect_done = esp_timer_get_time();
    r.sweep_bands(start);
    const bool dirty = r.finish_frame(dirty_out);

    const int64_t done = esp_timer_get_time();
    const uint32_t elapsed = static_cast<uint32_t>(done - start);
    const float pixel_error = (PX_TARGET - static_cast<float>(r.px)) / PX_TARGET;
    const float time_error = (RENDER_TARGET_US - static_cast<float>(elapsed)) / RENDER_TARGET_US;
    r.halo_gain = clamp(r.halo_gain + minf(pixel_error, time_error) * dt * 7);
    r.avg_us = average_sample(r.avg_us, elapsed);
    detail_tier.store(r.secondary_detail < 1, std::memory_order_relaxed);
    update_detail_tier(r, done, frame.waking);
    r.step_avg_us = average_sample(r.step_avg_us, step_done - start);
    r.collect_avg_us = average_sample(r.collect_avg_us, collect_done - step_done);
    r.sweep_avg_us = average_sample(r.sweep_avg_us, done - collect_done);
    r.max_us = std::max(r.max_us, elapsed);
    const bool animated_view = frame.view != ArcView::Details && frame.view != ArcView::Controls;
    if (animated_view && (arc_voice_is_busy(&s) || arc_overtake_is_active(&s))) {
        r.busy_avg_us = average_sample(r.busy_avg_us, elapsed);
        busy_ms_x10.store((r.busy_avg_us + 50) / 100, std::memory_order_relaxed);
    }
    measure_minimum_fps(r, animated_view, frame.waking, start, done);
    avg_ms_x10.store((r.avg_us + 50) / 100, std::memory_order_relaxed);
    max_ms_x10.store((r.max_us + 50) / 100, std::memory_order_relaxed);
    step_ms_x10.store((r.step_avg_us + 50) / 100, std::memory_order_relaxed);
    collect_ms_x10.store((r.collect_avg_us + 50) / 100, std::memory_order_relaxed);
    sweep_ms_x10.store((r.sweep_avg_us + 50) / 100, std::memory_order_relaxed);
    fps_x10.store(r.frame_interval_us ? (10000000U + r.frame_interval_us / 2) / r.frame_interval_us : 0,
                  std::memory_order_relaxed);
    last_render_ms.store(static_cast<uint32_t>(done / 1000), std::memory_order_relaxed);
    last_px.store(r.px, std::memory_order_relaxed);
    halo_gain_pct.store(static_cast<uint32_t>(r.halo_gain * 100 + .5f), std::memory_order_relaxed);
    return dirty;
}

extern "C" void arc_gfx_get_stats(arc_gfx_stats_t *out)
{
    const auto age_ms = static_cast<uint32_t>(arc_now_ms()) - last_render_ms.load(std::memory_order_relaxed);
    *out = {avg_ms_x10.load(std::memory_order_relaxed),   max_ms_x10.load(std::memory_order_relaxed),
            last_px.load(std::memory_order_relaxed),      halo_gain_pct.load(std::memory_order_relaxed),
            step_ms_x10.load(std::memory_order_relaxed),  collect_ms_x10.load(std::memory_order_relaxed),
            sweep_ms_x10.load(std::memory_order_relaxed), age_ms < 1000 ? fps_x10.load(std::memory_order_relaxed) : 0U,
            busy_ms_x10.load(std::memory_order_relaxed),  min_fps_x10.load(std::memory_order_relaxed),
            detail_tier.load(std::memory_order_relaxed)};
}
