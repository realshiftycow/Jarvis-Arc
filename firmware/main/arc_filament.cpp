#include "arc_filament.h"

#include <array>
#include <utility>

namespace filament {
namespace {

constexpr int VERT[][3] = {{-1, -1, -1}, {1, -1, -1}, {1, 1, -1}, {-1, 1, -1},
                           {-1, -1, 1},  {1, -1, 1},  {1, 1, 1},  {-1, 1, 1}};
constexpr int EDGE[][2] = {{0, 1}, {1, 2}, {2, 3}, {3, 0}, {0, 4}, {4, 5},
                           {5, 6}, {6, 7}, {7, 4}, {1, 5}, {2, 6}, {3, 7}};

constexpr Formation FORMS[] = {
    /* Paired */ {.24f,
                  1,
                  9,
                  1,
                  1.9f,
                  64,
                  {{0, 235, 160}, {30, 200, 255}, {215, 255, 240}, {0, 74, 96}},
                  nullptr,
                  &Filament::prePaired,
                  &Filament::nodePaired},
    /* Thinking */
    {.3f,
     1,
     16,
     1,
     2.4f,
     64,
     {{18, 214, 255}, {136, 124, 255}, {236, 250, 255}, {16, 56, 150}},
     &Filament::enterThinking,
     &Filament::preThinking,
     &Filament::nodeThinking},
    /* Screenshot */
    {0,
     0,
     14,
     1.2f,
     1.5f,
     64,
     {{40, 255, 170}, {190, 255, 232}, {255, 255, 255}, {0, 92, 80}},
     &Filament::enterScreenshot,
     &Filament::preScreenshot,
     &Filament::nodeScreenshot},
    /* PowerShell */
    {.46f,
     0,
     26,
     1,
     2,
     64,
     {{255, 160, 30}, {255, 92, 10}, {255, 240, 200}, {124, 46, 0}},
     nullptr,
     &Filament::prePowerShell,
     &Filament::nodePowerShell},
    /* Click */
    {0,
     1,
     14,
     1.3f,
     2.1f,
     64,
     {{110, 235, 255}, {20, 170, 255}, {255, 255, 255}, {0, 58, 120}},
     &Filament::enterClick,
     &Filament::preClick,
     &Filament::nodeClick},
    /* Type */
    {0,
     .2f,
     18,
     2.6f,
     2,
     64,
     {{90, 225, 255}, {255, 190, 70}, {255, 255, 255}, {0, 58, 112}},
     &Filament::enterType,
     &Filament::preType,
     &Filament::nodeType},
    /* Shortcut */
    {0,
     1,
     12,
     1.2f,
     1.7f,
     240,
     {{40, 215, 255}, {255, 180, 40}, {255, 255, 255}, {12, 48, 112}},
     &Filament::enterShortcut,
     &Filament::preShortcut,
     &Filament::nodeShortcut},
    /* Scroll */
    {0,
     .5f,
     14,
     1.5f,
     2.4f,
     64,
     {{60, 160, 255}, {20, 230, 220}, {225, 245, 255}, {12, 38, 124}},
     &Filament::enterScroll,
     &Filament::preScroll,
     &Filament::nodeScroll},
    /* AppLaunch */
    {0,
     0,
     10,
     1.1f,
     2.1f,
     150,
     {{255, 200, 80}, {40, 235, 200}, {255, 250, 225}, {0, 68, 100}},
     &Filament::enterAppLaunch,
     &Filament::preAppLaunch,
     &Filament::nodeAppLaunch},
    /* Speaking */
    {.36f,
     1,
     22,
     1.6f,
     1.9f,
     64,
     {{255, 178, 34}, {255, 108, 20}, {255, 244, 210}, {130, 46, 0}},
     nullptr,
     &Filament::preSpeaking,
     &Filament::nodeSpeaking},
    /* Fault */
    {.16f,
     .5f,
     20,
     1.4f,
     2,
     64,
     {{255, 40, 80}, {255, 132, 40}, {255, 226, 206}, {100, 0, 26}},
     &Filament::enterFault,
     &Filament::preFault,
     &Filament::nodeFault},
    /* Complete */
    {0,
     .3f,
     12,
     1.1f,
     2.2f,
     64,
     {{30, 255, 170}, {172, 255, 226}, {255, 252, 235}, {0, 80, 70}},
     &Filament::enterComplete,
     &Filament::preComplete,
     &Filament::nodeComplete},
    /* Wifi */ {.35f, 1, 15, 1, 1.75f, 64, ringPal(BLUE, CYAN), nullptr, &Filament::preWifi, &Filament::nodeWifi},
    /* Tunnel */
    {.24f, 1, 14, 1.24f, 1.85f, 64, ringPal(CYAN, {62, 92, 255}), nullptr, &Filament::preTunnel, &Filament::nodeTunnel},
    /* Ready */
    {.23f, .95f, 11, 1.04f, 1.86f, 64, ringPal({28, 226, 255}, {37, 112, 252}), nullptr, &Filament::preReady,
     &Filament::nodeReady},
    /* Waiting */
    {.22f,
     .85f,
     12,
     1,
     1.94f,
     64,
     {GOLD, MINT, {255, 244, 204}, {86, 48, 21}},
     nullptr,
     &Filament::preWaiting,
     &Filament::nodeWaiting},
    /* Ignition */
    {.58f,
     1,
     17,
     1.35f,
     2.04f,
     64,
     {GOLD, {255, 103, 23}, {255, 246, 217}, {104, 34, 4}},
     nullptr,
     &Filament::preIgnition,
     &Filament::nodeIgnition},
    /* Ota */
    {.32f, 1, 15, 1.28f, 2, 64, ringPal({39, 191, 255}, {154, 242, 255}), &Filament::enterOta, &Filament::preOta,
     &Filament::nodeOta},
    /* Listening */
    {.25f, 1, 11, 1, 1.88f, 64, ringPal({34, 227, 255}, {49, 110, 249}), nullptr, &Filament::preListening,
     &Filament::nodeListening},
    /* UserSpeaking */
    {.25f, 1, 19, 1.31f, 1.98f, 64, ringPal({57, 245, 255}, {30, 143, 255}), &Filament::enterUserSpeaking,
     &Filament::preUserSpeaking, &Filament::nodeUserSpeaking},
    /* Muted */
    {.18f,
     1,
     11,
     1,
     1.83f,
     64,
     {VIOLET, {111, 62, 231}, {238, 219, 255}, {48, 18, 98}},
     nullptr,
     &Filament::preMuted,
     &Filament::nodeMuted},
    /* Dormant */
    {.11f, 1, 9, 1, 1.75f, 64, ringPal({55, 139, 249}, {33, 73, 207}), nullptr, &Filament::preDormant,
     &Filament::nodeDormant},
    /* Desktop */
    {.39f,
     1,
     16,
     1.22f,
     1.8f,
     64,
     {MINT, {33, 176, 223}, {225, 255, 241}, {0, 69, 67}},
     nullptr,
     &Filament::preDesktop,
     &Filament::nodeDesktop},
    /* Reconnecting */
    {-.34f, 1, 16, 1, 2.4f, 64, ringPal({83, 161, 246}, {255, 166, 64}), &Filament::enterThinking,
     &Filament::preThinking, &Filament::nodeThinking},
    /* Waking */
    {.45f, 1, 11, 1, 1.88f, 64, ringPal({65, 160, 255}, CYAN), nullptr, &Filament::preListening,
     &Filament::nodeListening},
    /* Switching */
    {.3f, 1, 16, 1.29f, 2.4f, 64, ringPal({143, 125, 255}, {36, 241, 204}), &Filament::enterThinking,
     &Filament::preThinking, &Filament::nodeThinking}};
static_assert(std::size(FORMS) == static_cast<unsigned>(ArcScene::Switching) + 1);

} // namespace

const Formation &formation(ArcScene scene) { return FORMS[static_cast<unsigned>(scene)]; }

/* Target curves and choreography transcribed from the two approved Filament references. */
void Filament::prePaired()
{
    st.radius = 98 + 3 * fast_sinf(S.t * 1.4f);
    st.beat = fmodf(S.t * .3f, 1.35f);
    T.core.r = 48;
    T.core.i = .44f + .1f * fast_sinf(S.t * 1.4f);
    arc(0, false, [&](Arc &arc) {
        arc.r = 142;
        arc.tx = 1.16f;
        arc.tz = -.38f + .12f * fast_sinf(S.t * .21f);
        arc.spd = .62f;
        arc.span = TAU * .82f;
        arc.a = .66f;
        arc.head = 1.4f;
        arc.mix = .6f;
        arc.w = 2;
    });
}

void Filament::nodePaired(int i)
{
    const float u = static_cast<float>(i) / N;
    sph(st.radius, TAU * i / 12 + S.yaw, -1.36f + 2.72f * (i + .5f) / N);
    rX(.4f);
    rZ(.18f);
    const float d = u - st.beat + .17f;
    const float g = expf(-d * d / .0034f);
    o.b = .82f + 1.1f * g;
    o.heat = .7f * g;
    o.s = 1 + .35f * g;
    o.seg = .62f;
    o.xl = i + 12 < N ? i + 12 : -1;
    o.xa = .3f;
    o.mix = u * .7f;
}

void Filament::enterThinking() { st.spark_clock = 0; }

void Filament::preThinking()
{
    st.flow = S.t * .05f;
    st.kz = S.t * .28f;
    st.kx = .55f + .22f * fast_sinf(S.t * .43f);
    st.ky = .4f * fast_sinf(S.t * .31f);
    st.p0 = fmodf(S.t * .31f, 1);
    st.p1 = 1 - fmodf(S.t * .23f, 1);
    st.p2 = fmodf(S.t * .17f + .4f, 1);
    st.spark_clock += S.dt;
    if (st.spark_clock > .14f && S.tl > .7f) {
        st.spark_clock = 0;
        const int i = rnd(N);
        const int j = (i + 60 + rnd(7) - 3 + N) % N;
        if (length(nx[i] - nx[j], ny[i] - ny[j]) < 96) {
            spark(i, j, .18f);
        }
    }
    T.core.r = 24;
    T.core.i = .5f + .32f * vnoise(S.t * 6);
    arc(0, false, [&](Arc &arc) {
        arc.r = 146;
        arc.tx = 1.05f;
        arc.tz = .6f;
        arc.spd = 1.5f;
        arc.span = 1.7f;
        arc.a = .62f;
        arc.head = 1;
        arc.mix = .2f;
        arc.w = 2;
    });
    arc(1, false, [&](Arc &arc) {
        arc.r = 154;
        arc.tx = -.95f;
        arc.tz = -.9f;
        arc.spd = -1.15f;
        arc.span = 1.2f;
        arc.a = .52f;
        arc.head = .9f;
        arc.mix = .8f;
        arc.w = 2;
    });
    arc(2, true, [&](Arc &arc) {
        arc.r = 165;
        arc.spd = 2.4f;
        arc.span = .8f;
        arc.a = .46f;
        arc.head = .8f;
    });
}

void Filament::nodeThinking(int i)
{
    const float u = static_cast<float>(i) / N;
    const float tt = TAU * (u + st.flow);
    const float c3 = fast_cosf(3 * tt);
    const float r = 70 + 34 * c3;
    X = r * fast_cosf(2 * tt);
    Y = r * fast_sinf(2 * tt);
    Z = 54 * fast_sinf(3 * tt);
    rZ(st.kz);
    rX(st.kx);
    rY(st.ky);
    float d = wrapd(u, st.p0);
    float p = expf(-d * d / .0011f);
    d = wrapd(u, st.p1);
    p += expf(-d * d / .0011f);
    d = wrapd(u, st.p2);
    p += expf(-d * d / .0011f);
    if (p > 1.2f) {
        p = 1.2f;
    }
    o.b = .74f + 1.15f * p;
    o.heat = p;
    o.s = .9f + .6f * p;
    o.mix = (.5f - .5f * c3) * .85f;
    o.seg = .9f;
}

void Filament::enterScreenshot() { st.flash_cycle = -1; }

void Filament::preScreenshot()
{
    const float Ts = 1.7f;
    const float sp = fmodf(S.tl, Ts) / Ts;
    const float sw = floorf(S.tl / Ts);
    const float q = clamp(sp / .78f, 0, 1);
    st.sw = sw;
    st.on = sp < .78f ? 1 : 0;
    st.y = -80 + 160 * q;
    st.rx = -.4f + .05f * fast_sinf(S.t * .9f);
    st.ry = .26f * fast_sinf(S.t * .55f);
    if (sp >= .78f && st.flash_cycle != sw) {
        st.flash_cycle = sw;
        flash(1.7f, 1);
        kick(0, 0, 34);
    }
    st.develop = sp >= .78f ? 1 - (sp - .78f) / .22f : 0;
    T.core.r = 50;
    T.core.i = .16f;
    T.frame.hw = 124;
    T.frame.hh = 75;
    T.frame.a = .95f;
    T.frame.rx = st.rx;
    T.frame.ry = st.ry;
    X = -126;
    Y = st.y;
    Z = 16;
    rX(st.rx);
    rY(st.ry);
    const float ax = X;
    const float ay = Y;
    const float az = Z;
    X = 126;
    Y = st.y;
    Z = 16;
    rX(st.rx);
    rY(st.ry);
    beam(0, ax, ay, az, X, Y, Z, st.on ? 1 : 0);
    arc(0, true, [&](Arc &arc) {
        arc.r = 157;
        arc.spd = .1f;
        arc.a = .26f;
        arc.dash = 1;
    });
    arc(1, true, [&](Arc &arc) {
        arc.r = 165;
        arc.pha = -PI / 2;
        arc.span = TAU * maxf(.02f, q);
        arc.a = .66f;
        arc.head = st.on ? 1 : 0;
        arc.w = 2;
    });
}

void Filament::nodeScreenshot(int i)
{
    const int row = (i / 15);
    const int c = i % 15;
    const int col = (row & 1) ? 14 - c : c;
    X = (col - 7) * 16;
    Y = (row - 3.5f) * 18;
    const float d = Y - st.y;
    const float g = expf(-d * d / 170) * st.on;
    const int cap = !st.on || Y < st.y ? 1 : 0;
    const float pix = h2(i, st.sw);
    Z = 32 * g;
    o.b = cap ? .34f + 1 * pix + .5f * st.develop : .3f;
    o.b += 1.5f * g;
    o.heat = g + .5f * st.develop * pix;
    o.mix = cap ? pix * .85f : 0;
    o.s = 1.05f + .45f * g;
    o.seg = c == 14 ? .1f : .3f;
    if (row < 7) {
        o.xl = (row + 1) * 15 + (((row + 1) & 1) ? 14 - col : col);
        o.xa = .16f;
    }
    rX(st.rx);
    rY(st.ry);
}

void Filament::prePowerShell()
{
    const float tilt = .3f;
    const float ct = fast_cosf(tilt);
    const float sn = fast_sinf(tilt);
    const float pp = fmodf(S.t * .55f, 1);
    const int H = 86;
    const int up = -12;
    st.ip = pp * 2 * H - H;
    T.core.y = up;
    T.core.r = 34;
    T.core.i = .42f;
    arc(0, false, [&](Arc &arc) {
        arc.r = 92;
        arc.tx = PI / 2 + tilt;
        arc.cy = up - H * ct;
        arc.cz = -H * sn;
        arc.spd = .9f;
        arc.a = .62f;
        arc.dash = .55f;
    });
    arc(1, false, [&](Arc &arc) {
        arc.r = 92;
        arc.tx = PI / 2 + tilt;
        arc.cy = up + H * ct;
        arc.cz = H * sn;
        arc.spd = .9f;
        arc.a = .62f;
        arc.dash = .55f;
    });
    arc(2, false, [&](Arc &arc) {
        arc.r = 92;
        arc.tx = PI / 2 + tilt;
        arc.cy = up + st.ip * ct;
        arc.cz = st.ip * sn;
        arc.spd = -1.4f;
        arc.a = .7f * sqrtf(fast_sinf(PI * pp));
        arc.mix = .25f;
        arc.rate = 60;
        arc.w = 1.9f;
    });
    arc(3, true, [&](Arc &arc) {
        arc.r = 165;
        arc.spd = 1.8f;
        arc.span = 1.2f;
        arc.a = .44f;
        arc.head = .9f;
    });
    beam(0, 0, up - H * ct, -H * sn, 0, up + H * ct, H * sn, .36f);
}

void Filament::nodePowerShell(int i)
{
    const int c = (i / 12);
    const int j = i % 12;
    const int row = (c & 1) ? 11 - j : j;
    const float ang = TAU * c / 10 + S.yaw;
    X = 92 * fast_cosf(ang);
    Z = 92 * fast_sinf(ang);
    Y = (row - 5.5f) * 14.4f;
    const float hr = floorf(fmodf(S.t * (8 + 9 * hash(c * 31 + 7)) + hash(c * 17 + 3) * 18, 18));
    const float dist = hr - row;
    float b = dist == 0 ? 2 : dist > 0 && dist < 10 ? .16f + 1.1f * powf(1 - dist / 10, 1.2f) : .16f;
    b *= .78f + .44f * h2(i, floorf(S.t * 16));
    const float ds = Y - st.ip;
    b += .7f * expf(-ds * ds / 120);
    o.b = b;
    o.heat = dist == 0 ? 1 : dist == 1 ? .45f : 0;
    o.s = dist == 0 ? 1.6f : 1.05f;
    o.mix = clamp(dist / 10, 0, 1);
    o.seg = j < 11 ? .12f + .4f * minf(1, b) : 0;
    rX(.3f);
    Y -= 12;
}

void Filament::enterClick()
{
    st.t0 = 0;
    st.locked = false;
    st.lock_at = -9;
    st.target_x = inp.x;
    st.target_y = inp.y;
    S.px *= .12f;
    S.py *= .12f;
}

void Filament::preClick()
{
    if (st.target_x != inp.x || st.target_y != inp.y) {
        st.target_x = inp.x;
        st.target_y = inp.y;
        st.t0 = S.tl;
        st.locked = false;
    }
    const float el = S.tl - st.t0;
    st.acquire = easeIO(el / .6f);
    st.cx = S.px;
    st.cy = S.py;
    const float pr = length(st.cx, st.cy);
    if (!st.locked && el >= .62f) {
        st.locked = true;
        st.lock_at = S.tl;
        flash(2.2f, 1);
        kick(st.cx, st.cy, 120);
        shake(1.4f);
    } else if (st.locked && S.tl - st.lock_at > 1.5f) {
        st.lock_at = S.tl;
        flash(1, .4f);
        kick(st.cx, st.cy, 60);
    }
    const float since = S.tl - st.lock_at;
    st.glow = expf(-since * 4);
    st.k = 1 + 1.05f * (1 - st.acquire) + .14f * st.glow;
    st.wobble = .34f * (1 - st.acquire);
    T.core.x = st.cx;
    T.core.y = st.cy;
    T.core.r = 15;
    T.core.i = .6f;
    T.frame.hw = SCR_HW;
    T.frame.hh = SCR_HH;
    T.frame.a = .62f;
    T.frame.rx = 0;
    T.frame.ry = 0;
    beam(0, -SCR_HW, st.cy, 0, SCR_HW, st.cy, 0, .42f);
    beam(1, st.cx, -SCR_HH, 0, st.cx, SCR_HH, 0, .42f);
    if (since < .6f) {
        const float q = since / .6f;
        arc(0, false, [&](Arc &arc) {
            arc.cx = st.cx;
            arc.cy = st.cy;
            arc.r = 12 + minf(52, 160 - pr) * easeOut(q);
            arc.a = .95f * powf(1 - q, 1.4f);
            arc.rate = 40;
            arc.w = 2;
        });
    }
    arc(1, true, [&](Arc &arc) {
        arc.r = 163;
        arc.pha = atan2f(st.cy, st.cx) - .26f;
        arc.span = .52f;
        arc.a = .8f * minf(1, pr / 24);
        arc.w = 2.4f;
    });
    arc(2, true, [&](Arc &arc) {
        arc.r = 168;
        arc.spd = -.3f;
        arc.a = .22f;
        arc.dash = 1;
        arc.mix = 1;
    });
}

void Filament::nodeClick(int i)
{
    float n;
    float rr;
    float zz;
    float rot;
    float li;
    float ring;
    if (i < 48) {
        ring = 0;
        li = i;
        n = 48;
        rr = 40;
        zz = -56;
        rot = S.t;
    } else if (i < 88) {
        ring = 1;
        li = i - 48;
        n = 40;
        rr = 26;
        zz = 0;
        rot = -S.t * 1.6f;
    } else {
        ring = 2;
        li = i - 88;
        n = 32;
        rr = 12;
        zz = 56;
        rot = S.t * 2.4f;
    }
    const float a = TAU * li / n + rot;
    X = rr * st.k * fast_cosf(a);
    Y = rr * st.k * fast_sinf(a);
    Z = zz * (.1f + 1.15f * (1 - st.acquire));
    rX(st.wobble * fast_sinf(S.t * 2.9f));
    rY(st.wobble * fast_cosf(S.t * 2.2f));
    X += st.cx;
    Y += st.cy;
    const bool gap = ring == 0 ? fmodf(li, 12) == 0 || fmodf(li, 12) == 11 : ring == 1 ? fmodf(li, 10) == 0 : false;
    o.seg = li < n - 1 && !gap ? .9f : 0;
    if (li == n - 1 && !gap) {
        o.xl = i - li;
        o.xa = .9f;
    }
    o.b = .8f + .22f * ring + .7f * st.glow;
    o.heat = st.glow * (.4f + .3f * ring);
    o.mix = ring == 1 ? .7f : 0;
    o.s = ring == 2 ? .7f : .9f;
}

void Filament::enterType()
{
    st.keystroke = 0;
    st.next = .12f;
    st.kf = 0;
    st.new_keystroke = false;
}

void Filament::preType()
{
    st.new_keystroke = false;
    while (S.tl >= st.next) {
        st.keystroke++;
        st.new_keystroke = true;
        float gap = .08f + .09f * hash(st.keystroke * 13 + 1);
        if (hash(st.keystroke * 29 + 3) < .18f) {
            gap += .2f;
        }
        st.next += gap;
        st.kf = 1;
        flash(.55f, 0);
    }
    st.kf *= expf(-S.dt * 9);
    st.rune_dir = S.px > 0 ? -1 : 1;
    T.core.x = S.px;
    T.core.y = S.py;
    T.core.r = 17;
    T.core.i = .36f;
    T.frame.hw = SCR_HW;
    T.frame.hh = SCR_HH;
    T.frame.a = .56f;
    T.frame.rx = 0;
    T.frame.ry = 0;
    const float pr = length(S.px, S.py);
    arc(1, true, [&](Arc &arc) {
        arc.r = 163;
        arc.pha = atan2f(S.py, S.px) - .2f;
        arc.span = .4f;
        arc.a = .62f * minf(1, pr / 24);
        arc.w = 2.4f;
    });
    arc(2, true, [&](Arc &arc) {
        arc.r = 168;
        arc.spd = .25f;
        arc.a = .22f;
        arc.dash = 1;
        arc.mix = 1;
    });
}

void Filament::nodeType(int i)
{
    const float px = S.px;
    const float py = S.py;
    if (i < 56) {
        const int grp = (i >> 2);
        const int q = (i & 3);
        const int slot = ((st.keystroke - grp) % 14 + 14) % 14;
        const int g = st.keystroke - slot;
        const float cx = px + st.rune_dir * (11 + slot * 13);
        const bool space = hash(g * 91 + 5) < .14f;
        const int vis = fabsf(cx) < SCR_HW - 3 ? 1 : 0;
        const float hx = floorf(h2(g, q * 2) * 3) - 1;
        const float hy = q == 0 ? -1 : q == 3 ? 1 : floorf(h2(g, q * 2 + 1) * 3) - 1;
        X = cx + hx * 4.3f;
        Y = py + hy * 8.5f;
        Z = slot == 0 ? 34 * st.kf : 0;
        o.b = space ? 0 : vis * (slot == 0 ? 1.7f : .2f + 1.1f * powf(1 - static_cast<float>(slot) / 14, .8f));
        o.heat = slot == 0 ? st.kf : 0;
        o.seg = q < 3 && !space ? .95f * vis : 0;
        o.tp = st.new_keystroke && slot == 0;
        o.s = .8f;
    } else if (i < 100) {
        const int j = i - 56;
        const float ph = S.t * .45f;
        const float s = fmodf(static_cast<float>(j) / 44 + ph, 1);
        const float sn = fmodf(static_cast<float>(j + 1) / 44 + ph, 1);
        const int sd = px > 0 ? -1 : 1;
        X = bez(s, sd * 46, sd * 128, px - sd * 26, px + 1);
        Y = bez(s, 52, -58, py - 84, py - 2);
        Z = bez(s, -330, -210, -56, 0);
        o.b = sstep(0, .08f, s) * (1 - sstep(.94f, 1, s)) * (1.3f + .5f * s);
        o.s = 1 + .5f * s;
        o.mix = 1;
        o.heat = .5f * s * s;
        o.seg = j < 43 && sn > s ? .8f : 0;
        o.tp = s < st.stream_phases[j] - .5f;
        st.stream_phases[j] = s;
    } else if (i < 106) {
        const int q = i - 100;
        X = px;
        Y = py - 14 + q * 5.6f;
        Z = 0;
        o.b = 1.1f + .8f * st.kf;
        o.heat = .35f + .65f * st.kf;
        o.seg = q < 5 ? 1 : 0;
        o.s = .8f;
    } else {
        const int q = i - 106;
        X = px + st.rune_dir * (q * 15 - 8);
        Y = py + 16;
        Z = 0;
        const int vis = fabsf(X) < SCR_HW - 3 ? 1 : 0;
        o.b = .36f * vis;
        o.s = .6f;
        o.seg = q < 13 && fabsf(X + st.rune_dir * 15) < SCR_HW - 3 ? .34f : 0;
    }
}

void Filament::enterShortcut()
{
    st.flash_cycle = -1;
    st.flash_time = -9;
}

void Filament::preShortcut()
{
    const float Tt = 1.9f;
    const float ph = fmodf(S.tl, Tt) / Tt;
    const float cyc = floorf(S.tl / Tt);
    const int K = inp.keys == 3 ? 3 : 2;
    const int n = N / K;
    st.key_count = K;
    st.group_size = n;
    st.mod = sstep(0, .16f, ph) - sstep(.74f, .9f, ph);
    st.tap = sstep(.26f, .34f, ph) - sstep(.6f, .78f, ph);
    const auto sb = [&]() {
        sparkNear(
            [&]() {
                const int g = rnd(K);
                return std::pair<int, int>{g * n + rnd(n), (g + 1) % K * n + rnd(n)};
            },
            8, .22f);
    };
    if (ph >= .34f && st.flash_cycle != cyc) {
        st.flash_cycle = cyc;
        st.flash_time = S.tl;
        flash(1.7f, .8f);
        kick(0, 0, 70);
        for (int q = 0; q < 3; q++) {
            sb();
        }
    }
    if (st.tap > .9f && random_unit() < S.dt * 6) {
        sb();
    }
    st.glow = expf(-(S.tl - st.flash_time) * 4);
    st.bond = .16f + .95f * st.tap;
    st.ry = .3f * fast_sinf(S.t * .6f);
    for (int g = 0; g < K; g++) {
        const bool key = g == K - 1;
        const float pr = key ? st.tap : st.mod;
        const int d = K == 2 ? 68 : 70;
        if (K == 2) {
            X = (g ? 1 : -1) * (d - (key ? 16 * st.tap : 0));
            Y = 0;
        } else {
            const float a = std::array<float, 3>{PI * 7 / 6, PI * 11 / 6, PI / 2}[g];
            const float dd = d - (key ? 16 * st.tap : 0);
            X = fast_cosf(a) * dd;
            Y = fast_sinf(a) * dd + 2;
        }
        Z = -30 * pr;
        rX(.22f);
        rY(st.ry);
        auto &c = st.key_centers[g];
        c[0] = X;
        c[1] = Y;
        c[2] = Z;
        glint(g, X, Y, Z, key ? 22 : 24, .22f + .75f * pr + (key ? .6f * st.glow : 0));
    }
    T.core.r = 20;
    T.core.i = .1f + .6f * st.tap;
    arc(0, true, [&](Arc &arc) {
        arc.r = 150;
        arc.pha = -PI / 2 - PI * st.tap;
        arc.span = TAU * st.tap + .01f;
        arc.a = .6f * st.tap;
        arc.mix = 1;
        arc.w = 2;
    });
    arc(1, true, [&](Arc &arc) {
        arc.r = 168;
        arc.spd = .15f;
        arc.a = .28f;
        arc.dash = 1;
    });
}

void Filament::nodeShortcut(int i)
{
    const int K = st.key_count;
    const int n = st.group_size;
    const int g = (i / n);
    const int li = i - g * n;
    const bool key = g == K - 1;
    const float pr = key ? st.tap : st.mod;
    auto &c = st.key_centers[g];
    const float Rg = (key ? K == 2 ? 41 : 33 : K == 2 ? 48 : 38) * (1 - .1f * pr);
    sph(Rg, TAU * li / 10 + S.t * ((g & 1) ? -.9f : .9f), -1.3f + 2.6f * (li + .5f) / n);
    Z *= 1 - .3f * pr;
    rX(.22f);
    rY(st.ry);
    X += c[0];
    Y += c[1];
    Z += c[2];
    o.b = .78f + .5f * pr + .5f * st.glow;
    o.heat = st.glow * (key ? 1 : .4f);
    o.mix = key ? 1 : 0;
    o.s = .9f;
    o.seg = li < n - 1 ? .55f : g < K - 1 ? st.bond : 0;
    if (li % 5 == 2 && (K == 3 || g == 0)) {
        o.xl = (g + 1) % K * n + li;
        o.xa = st.bond * .5f;
    } else if (li + 10 < n) {
        o.xl = i + 10;
        o.xa = .24f;
    }
}

void Filament::enterScroll() { st.angle = 0; }

void Filament::preScroll()
{
    const int dir = inp.dir;
    const float Tf = .5f;
    const float f = fmodf(S.tl, Tf) / Tf;
    st.dir = dir;
    st.angle += dir * (TAU / 6) / Tf * 4.26f * expf(-4.2f * f) * S.dt;
    st.ry = .25f * fast_sinf(S.t * .5f);
    beam(0, -106, -90, 0, -106, 90, 0, .26f);
    beam(1, 106, -90, 0, 106, 90, 0, .26f);
    if (!dir) return;
    const float th = fmodf(fmodf(S.tl * .12f * dir, 1) + 1, 1);
    T.core.x = 106;
    T.core.y = -74 + 148 * th;
    T.core.r = 10;
    T.core.i = .85f;
    const float fp = fmodf(S.tl * .85f, 1);
    const float al = .75f * fast_sinf(PI * fp);
    const float sp = .55f;
    if (dir > 0) {
        arc(0, true, [&](Arc &arc) {
            arc.r = 164;
            arc.pha = -PI / 2 + fp * PI - sp;
            arc.span = sp;
            arc.a = al;
            arc.head = 1;
            arc.rate = 20;
            arc.w = 2;
        });
        arc(1, true, [&](Arc &arc) {
            arc.r = 164;
            arc.pha = -PI / 2 - fp * PI + sp;
            arc.span = -sp;
            arc.a = al;
            arc.head = 1;
            arc.rate = 20;
            arc.w = 2;
        });
    } else {
        arc(0, true, [&](Arc &arc) {
            arc.r = 164;
            arc.pha = PI / 2 - fp * PI + sp;
            arc.span = -sp;
            arc.a = al;
            arc.head = 1;
            arc.rate = 20;
            arc.w = 2;
        });
        arc(1, true, [&](Arc &arc) {
            arc.r = 164;
            arc.pha = PI / 2 + fp * PI - sp;
            arc.span = sp;
            arc.a = al;
            arc.head = 1;
            arc.rate = 20;
            arc.w = 2;
        });
    }
}

void Filament::nodeScroll(int i)
{
    const int k = (i / 20);
    const int j = i % 20;
    const int jj = (k & 1) ? 19 - j : j;
    const float xw = static_cast<float>(jj) / 19 * 2 - 1;
    const float ax = fabsf(xw);
    const float ang = k * TAU / 6 + st.angle - st.dir * ax * .4f;
    X = xw * 80;
    Y = 96 * fast_sinf(ang);
    Z = 96 * fast_cosf(ang);
    const float fr = clamp(Z / 96 * 1.4f + .25f, 0, 1);
    const float ap = 1 - ax;
    o.b = .08f + 1.05f * fr + .5f * ap * ap * fr;
    o.heat = ap * ap * ap * fr * .85f;
    o.mix = ax;
    o.seg = j < 19 ? .95f : 0;
    o.s = .85f + .45f * ap * fr;
    rY(st.ry);
    rX(-.08f);
}

void Filament::enterAppLaunch() { st.born = -1; }

void Filament::preAppLaunch()
{
    const float Tc = 2.6f;
    st.base = S.tl / Tc;
    const float hb = st.base * 2;
    const float born = floorf(hb);
    const float q = hb - born;
    if (st.born != born) {
        st.born = born;
        flash(1.3f, .5f);
        kick(0, 0, 40);
    }
    T.core.r = 28;
    T.core.i = .36f + .34f * (1 - q);
    arc(0, true, [&](Arc &arc) {
        arc.r = 14 + 150 * easeOut(q);
        arc.a = .75f * powf(1 - q, 1.4f);
        arc.rate = 40;
        arc.mix = .2f;
        arc.w = 2;
    });
    arc(1, false, [&](Arc &arc) {
        arc.r = 152;
        arc.tx = 1.1f;
        arc.tz = .5f;
        arc.spd = 1.3f;
        arc.span = 2.2f;
        arc.a = .36f;
        arc.head = .9f;
        arc.mix = 1;
    });
    arc(2, true, [&](Arc &arc) {
        arc.r = 168;
        arc.spd = -.1f;
        arc.a = .24f;
        arc.dash = 1;
    });
    for (int j = 0; j < NRAY; j += 2) {
        ray(j, 8 + 56 * q, 8 + 56 * q + 50 * (1 - q), .9f * (1 - q) * (1 - q));
    }
}

void Filament::nodeAppLaunch(int i)
{
    const int cq = i < 60 ? 0 : 1;
    const int e = (i % 60 / 5);
    const int j = i % 5;
    const float ph = fmodf(st.base + cq * .5f, 1);
    const float half = 6 + 68 * powf(ph, .85f);
    const float vis = sstep(0, .08f, ph) * (1 - sstep(.84f, .99f, ph));
    const auto &va = VERT[EDGE[e][0]];
    const auto &vb = VERT[EDGE[e][1]];
    const float tt = static_cast<float>(j) / 4;
    X = lerp(va[0], vb[0], tt) * half;
    Y = lerp(va[1], vb[1], tt) * half;
    Z = lerp(va[2], vb[2], tt) * half;
    rY(S.t * .42f + (1 - ph) * (1 - ph) * 5 + cq * .8f);
    rX(.58f + .18f * fast_sinf(S.t * .4f));
    rZ(.22f);
    const bool corner = j == 0 || j == 4;
    o.b = vis * (corner ? 1.2f : .8f);
    o.heat = powf(1 - ph, 3) * .9f;
    o.mix = sstep(.1f, .7f, ph);
    o.s = corner ? 1.25f : .7f;
    o.seg = j < 4 || e < 8 ? vis : 0;
    o.spoke = j == 0 && e != 4 && e < 9 ? .55f * vis * powf(1 - ph, 1.5f) : 0;
}

void Filament::preSpeaking()
{
    const auto &au = S.au;
    T.core.r = 26 + 26 * au.rms;
    T.core.i = .8f + 1.4f * au.rms;
    T.core.streak = .22f + .9f * au.rms;
    arc(0, true, [&](Arc &arc) {
        arc.r = 134;
        arc.a = .18f + .6f * au.bass;
        arc.amp = 1.5f + 9 * au.bass;
        arc.wspd = 2.2f;
        arc.mix = .1f;
        arc.rate = 16;
        arc.w = 1.8f;
    });
    arc(1, true, [&](Arc &arc) {
        arc.r = 148;
        arc.a = .13f + .55f * au.mid;
        arc.amp = 1 + 6.5f * au.mid;
        arc.wspd = -3.1f;
        arc.mix = .5f;
        arc.rate = 16;
        arc.w = 1.5f;
    });
    arc(2, true, [&](Arc &arc) {
        arc.r = 161;
        arc.a = .1f + .5f * au.high;
        arc.amp = .8f + 4.5f * au.high;
        arc.wspd = 4.3f;
        arc.mix = .9f;
        arc.rate = 16;
        arc.w = 1.3f;
    });
    if (view != ArcView::Overtake) {
        arc(3, true, [&](Arc &arc) {
            arc.r = 117;
            arc.a = .09f + .38f * au.rms;
            arc.amp = 1.2f + 6 * au.rms;
            arc.wspd = 1.7f;
            arc.mix = .22f;
            arc.rate = 16;
            arc.w = 1.15f;
        });
    }
    const float lim = 100 + 10 * au.bass;
    const float bands[] = {au.bass, au.mid, au.high, au.rms};
    for (int j = 0; j < NRAY; j++) {
        const float bd = bands[((j & 3))] * (.5f + .9f * vnoise(S.t * 9 + j * 3.1f));
        ray(j, lim, lim + 3 + 26 * bd, .1f + .75f * bd);
    }
}

void Filament::nodeSpeaking(int i)
{
    const auto &au = S.au;
    if (i < 84) {
        const float th = TAU * i / 12 + S.yaw;
        const float ph = -1.33f + 2.66f * (i + .5f) / 84;
        const float wv = fast_sinf(4 * ph - S.t * 7.5f);
        sph(88 * (1 + .12f * au.bass + .2f * au.mid * wv + .13f * au.high * fast_sinf(5 * th + S.t * 12)), th, ph);
        o.b = .66f + .9f * au.rms + .5f * au.mid * maxf(0, wv);
        o.heat = .25f * au.rms + .5f * au.high * h2(i, floorf(S.t * 20));
        o.mix = .12f;
        o.seg = i < 83 ? .5f : 0;
        o.xl = i + 12 < 84 ? i + 12 : -1;
        o.xa = .24f;
        o.spoke = i % 6 == 0 ? .06f + .24f * au.rms : 0;
    } else {
        const int li = i - 84;
        sph(38 * (1 + .55f * au.rms + .2f * au.bass), TAU * li / 12 - S.yaw * 1.7f, -1.2f + 2.4f * (li + .5f) / 36);
        o.b = .9f + au.rms;
        o.heat = .45f + .5f * au.rms;
        o.mix = .85f;
        o.s = .8f;
        o.seg = li < 35 ? .7f : 0;
        o.xl = li + 12 < 36 ? i + 12 : -1;
        o.xa = .3f;
        o.spoke = (li & 1) ? .22f + .5f * au.rms : 0;
    }
    rX(.3f);
}

void Filament::enterFault() { st.snap_cycle = -1; }

void Filament::preFault()
{
    const float Tt = 2.2f;
    const float ph = fmodf(S.tl, Tt) / Tt;
    const float cyc = floorf(S.tl / Tt);
    const float ten = ph < .8f ? easeIO(ph / .8f) : 0;
    st.tension = ten;
    st.gap = 32 - 28 * ten;
    if (ph >= .8f && st.snap_cycle != cyc) {
        st.snap_cycle = cyc;
        flash(2.2f, .9f);
        kick(0, 0, 190);
        shake(7);
        for (int q = 0; q < 5; q++) {
            sparkNear([&]() { return std::pair<int, int>{rnd(N), rnd(N)}; }, q < 2 ? 1 : 4, .28f);
        }
    }
    if (ten > .5f && random_unit() < S.dt * 6) {
        const int i = rnd(N);
        spark(i, (i + 4) % N, .16f);
    }
    const float gT = floorf(S.t / .29f);
    const float gf = S.t / .29f - gT;
    st.gl = gf < .24f && hash(gT * 3) < .65f ? 1 : 0;
    st.glitch_y = (hash(gT * 5 + 1) - .5f) * 150;
    st.glitch_x = (hash(gT * 7 + 2) > .5f ? 1 : -1) * (9 + 13 * hash(gT * 11 + 3));
    T.core.r = 22 + 24 * ten;
    T.core.i = .45f + 1.1f * ten + .2f * vnoise(S.t * 17);
    arc(0, true, [&](Arc &arc) {
        arc.r = 160;
        arc.pha = -PI / 2;
        arc.span = TAU * clamp(ph / .8f, .02f, 1);
        arc.a = .7f;
        arc.head = 1;
        arc.mix = ten;
        arc.w = 2;
    });
    arc(1, true, [&](Arc &arc) {
        arc.r = 168;
        arc.spd = (hash(floorf(S.t * 5)) - .5f) * 7;
        arc.a = .44f;
        arc.dash = 1;
    });
    arc(2, true, [&](Arc &arc) {
        arc.r = 150;
        arc.spd = -2.6f;
        arc.span = .5f;
        arc.a = .36f * (hash(floorf(S.t * 9) + 50) < .6f ? 1 : .1f);
        arc.mix = 1;
    });
}

void Filament::nodeFault(int i)
{
    const int m = i % 12;
    const int sec = (m / 4);
    const int hemi = i >= 60 ? 1 : 0;
    const float tw = st.gap / 32 * .22f * (hemi ? 1 : -1);
    sph(88, TAU * m / 12 + S.yaw + tw, -1.36f + 2.72f * (i + .5f) / N);
    const float thc = TAU * (sec * 4 + 1.5f) / 12 + S.yaw;
    const float phc = hemi ? .62f : -.62f;
    const float cc = fast_cosf(phc);
    const float jit = .3f + .7f * (1 - st.tension);
    const float fr = floorf(S.t * 30);
    X += cc * fast_cosf(thc) * st.gap + (h2(i, fr) - .5f) * 5 * jit;
    Y += -fast_sinf(phc) * st.gap + (h2(i + 500, fr) - .5f) * 5 * jit;
    Z += cc * fast_sinf(thc) * st.gap;
    rX(.35f);
    if (st.gl && fabsf(Y - st.glitch_y) < 13) {
        X += st.glitch_x;
    }
    o.b = h2(i, floorf(S.t * 11)) < .1f ? .12f : .9f;
    o.heat = st.tension * .5f;
    o.mix = st.tension;
    o.seg = m % 4 != 3 ? .8f : 0;
    if (i + 12 < N && (i >= 60) == (i + 12 >= 60)) {
        o.xl = i + 12;
        o.xa = .4f;
    }
    o.spoke = h2(i, floorf(S.t * 8)) < .06f ? .5f : 0;
}

void Filament::enterComplete()
{
    st.lock = false;
    st.lock_time = 0;
}

void Filament::preComplete()
{
    const float tl = S.tl;
    const float lockT = 1.05f;
    st.rot = S.t * .14f;
    if (tl >= lockT && !st.lock) {
        st.lock = true;
        st.lock_time = tl;
        flash(2.4f, 1.2f);
        kick(0, 0, 150);
        shake(2.5f);
    }
    const float since = st.lock ? tl - st.lock_time : -1;
    constexpr float burst_duration = .9f, ring_fade_duration = .24f;
    const float ring_gain = 1 - sstep(burst_duration, burst_duration + ring_fade_duration, since);
    T.core.r = 34 + 4 * fast_sinf(S.t * 1.6f);
    T.core.i = st.lock ? 1 + .12f * fast_sinf(S.t * 1.6f) : .25f + .5f * tl / lockT;
    T.core.streak = st.lock ? .45f : 0;
    arc(0, true, [&](Arc &arc) {
        arc.r = 142;
        arc.spd = .05f;
        arc.a = (st.lock ? .4f : .12f) * ring_gain;
        arc.mix = .3f;
        arc.w = 1.4f;
        if (since >= burst_duration) arc.rate = 16;
    });
    arc(1, true, [&](Arc &arc) {
        arc.r = 164;
        arc.pha = -PI / 2;
        arc.span = TAU * clamp(tl / lockT, .02f, 1);
        arc.a = .7f * ring_gain;
        arc.head = st.lock ? 0 : 1;
        arc.w = 2.4f;
        if (since >= burst_duration) arc.rate = 16;
    });
    if (since >= 0 && since < burst_duration) {
        const float q = since / burst_duration;
        arc(2, true, [&](Arc &arc) {
            arc.r = 110 + 52 * easeOut(q);
            arc.a = .85f * powf(1 - q, 1.5f);
            arc.rate = 40;
            arc.mix = 1;
            arc.w = 2;
        });
        for (int j = 0; j < NRAY; j++) {
            ray(j, 34 + 74 * q, 34 + 74 * q + 46 * (1 - q), (1 - q) * (1 - q) * ((j & 1) ? .5f : .9f));
        }
    }
    st.gl = fmodf(S.t * .9f, TAU);
    st.wx = .15f * fast_sinf(S.t * .6f);
    st.wy = .15f * fast_cosf(S.t * .5f);
}

void Filament::nodeComplete(int i)
{
    float ang;
    float r;
    float z;
    float w = 1.0f;
    if (i < 80) {
        const int c = (i / 8);
        const int j = i % 8;
        const bool outer = j < 4;
        const int q = outer ? j : 7 - j;
        const float lit = clamp((S.tl - .25f - c * .07f) / .12f, 0, 1);
        ang = (c + (q - 1.5f) * .2f) * TAU / 10 + st.rot - PI / 2;
        r = outer ? 108 : 88;
        z = 0;
        o.b = .2f + .9f * lit;
        o.heat = lit > 0 && lit < 1 ? 1 : 0;
        o.seg = j < 7 ? .9f : 0;
        if (j == 7) {
            o.xl = c * 8;
            o.xa = .9f;
        }
        o.mix = outer ? 0 : .5f;
    } else if (i < 110) {
        const int li = i - 80;
        ang = TAU * li / 30 - st.rot * 1.6f;
        r = 57;
        z = 26;
        w = .5f;
        o.b = .85f;
        o.s = .8f;
        o.seg = li < 29 ? .75f : 0;
        if (li == 29) {
            o.xl = 80;
            o.xa = .75f;
        }
        o.mix = .8f;
        o.spoke = li % 3 == 0 ? .26f : 0;
    } else {
        const int li = i - 110;
        ang = TAU * li / 10 + st.rot * 3;
        r = 19;
        z = 48;
        w = .3f;
        o.b = 1.1f;
        o.s = .8f;
        o.heat = .6f;
        o.seg = li < 9 ? .9f : 0;
        if (li == 9) {
            o.xl = 110;
            o.xa = .9f;
        }
        o.mix = 1;
    }
    X = r * fast_cosf(ang);
    Y = r * fast_sinf(ang);
    Z = z;
    rX(st.wx);
    rY(st.wy);
    float d = fmodf(ang - st.gl, TAU);
    if (d > PI) {
        d -= TAU;
    }
    if (d < -PI) {
        d += TAU;
    }
    const float g = expf(-d * d / .06f);
    o.b += .9f * g * w;
    o.heat += .6f * g * w;
}

void Filament::preWifi()
{
    st.scan = fmodf(S.t * .38f, 1);
    st.bearing = S.t * 1.35f;
    T.core.r = 38;
    T.core.i = .62f;
    T.core.streak = .23f;
    arc(0, false, [&](Arc &arc) {
        arc.r = 101;
        arc.tx = .96f;
        arc.tz = -.32f;
        arc.pha = st.bearing - 1.54f;
        arc.span = 1.54f;
        arc.a = .86f;
        arc.head = 1.16f;
        arc.mix = .76f;
        arc.w = 1.6f;
    });
    arc(1, false, [&](Arc &arc) {
        arc.r = 118;
        arc.tx = .96f;
        arc.tz = -.32f;
        arc.spd = -.21f;
        arc.span = 5.7f;
        arc.a = .29f;
        arc.dash = .88f;
        arc.mix = .34f;
        arc.w = 1.2f;
    });
    const float bearing = st.bearing;
    const float x = 105 * fast_cosf(bearing);
    const float y = 105 * fast_sinf(bearing);
    beam(0, 0, 0, 0, x * fast_cosf(.32f) + y * fast_cosf(.96f) * fast_sinf(.32f), -x * fast_sinf(.32f) + y * fast_cosf(.96f) * fast_cosf(.32f),
         y * fast_sinf(.96f), .31f);
    if (inp.hotspot || inp.ble == ARC_BLE_WAKING) {
        const float a = -S.t * 1.62f;
        const int radius = 120;
        const float tilt = .68f;
        const float rot = .72f;
        arc(2, false, [&](Arc &arc) {
            arc.r = radius;
            arc.tx = tilt;
            arc.tz = rot;
            arc.pha = a - 1.7f;
            arc.span = 1.7f;
            arc.a = .84f;
            arc.head = 1.26f;
            arc.mix = 1;
            arc.w = 1.36f;
        });
        const float bx = radius * fast_cosf(a);
        const float by = radius * fast_sinf(a) * fast_cosf(tilt);
        glint(0, bx * fast_cosf(rot) - by * fast_sinf(rot), bx * fast_sinf(rot) + by * fast_cosf(rot), radius * fast_sinf(a) * fast_sinf(tilt), 14,
              1.08f);
    }
}

void Filament::nodeWifi(int i)
{
    const float layer = floorf(static_cast<float>(i) / 30);
    const float u = static_cast<float>(i % 30) / 29;
    const float a = TAU * u + layer * .26f + S.yaw * .4f;
    const float sweep = pulse(u, fmodf(fmodf(st.bearing / TAU, 1) + 1, 1), .007f);
    const float wave = pulse(layer / 4, st.scan, .024f);
    const float r = 31 + layer * 25 + 2.5f * fast_sinf(S.t * 2 - layer);
    X = r * fast_cosf(a);
    Y = r * fast_sinf(a);
    Z = (layer - 1.5f) * 15 + 5 * fast_sinf(a * 4);
    rX(.96f);
    rZ(-.32f);
    o.b = .55f + .47f * wave + 1 * sweep;
    o.s = .76f + .29f * wave + .19f * sweep;
    o.heat = .36f * wave + .68f * sweep;
    o.mix = .26f + .5f * wave;
    o.seg = i % 30 == 29 ? .16f : .86f;
    o.xl = i % 6 == 0 && i + 30 < N ? i + 30 : -1;
    o.xa = .2f + .21f * sweep;
}

void Filament::preTunnel()
{
    const float q = sstep(.1f, 2.1f, S.tl);
    const float cycle = .5f + .5f * fast_cosf(S.t * 1.24f);
    st.lock = q;
    st.spread = lerp(1, .34f + .47f * cycle, q);
    st.p = fmodf(S.t * .45f, 1);
    T.core.r = 29 + 7 * q;
    T.core.i = .43f + .42f * q;
    T.core.streak = .3f + .24f * q;
    arc(0, false, [&](Arc &arc) {
        arc.r = 124;
        arc.tx = .95f;
        arc.tz = .54f;
        arc.spd = 1.12f;
        arc.span = 2.1f;
        arc.head = 1.12f;
        arc.a = .62f;
        arc.mix = 0;
    });
    arc(1, false, [&](Arc &arc) {
        arc.r = 132;
        arc.tx = -.82f;
        arc.tz = -.58f;
        arc.spd = -1.12f;
        arc.span = 2.1f;
        arc.head = 1.12f;
        arc.a = .65f;
        arc.mix = 1;
    });
    arc(2, true, [&](Arc &arc) {
        arc.r = 113;
        arc.pha = -PI / 2;
        arc.span = TAU * q;
        arc.head = .8f;
        arc.a = .28f + .25f * q;
        arc.w = 1.3f;
    });
    for (int j = 0; j < NRAY; j++) {
        const bool hit = j % 4 == 0;
        ray(j, 104, hit ? 118 : 107, hit ? .28f * q : .11f);
    }
}

void Filament::nodeTunnel(int i)
{
    const int half = i >= 60 ? 1 : 0;
    const int d = half ? -1 : 1;
    const float u = static_cast<float>(i % 60) / 59;
    const float a = d * (u * TAU + S.t * .72f);
    const float blend = sstep(0, .085f, u) * (1 - sstep(.915f, 1, u));
    const float r = lerp(59, half ? 95 : 87, blend);
    X = r * fast_cosf(a);
    Y = r * fast_sinf(a);
    Z = 14 * fast_sinf(a * 2);
    rX(.84f * d * st.spread);
    rZ(.51f * d * st.spread);
    const float g = pulse(u, st.p, .003f);
    o.b = .75f + 1.2f * g;
    o.heat = .73f * g;
    o.mix = half ? .91f : .12f;
    o.s = .8f + .36f * g;
    o.seg = .86f;
    o.spoke = i % 15 == 0 ? .16f + .18f * st.lock : 0;
}

void Filament::preReady()
{
    st.breath = .5f + .5f * fast_sinf(S.t * 1.56f);
    st.p = fmodf(S.t * .2f, 1);
    T.core.r = 45;
    T.core.i = 1.15f + .25f * st.breath;
    T.core.streak = .39f;
    arc(0, false, [&](Arc &arc) {
        arc.r = 108;
        arc.tx = .76f;
        arc.tz = .28f;
        arc.spd = .4f;
        arc.span = 5.64f;
        arc.a = .46f;
        arc.head = .74f;
        arc.mix = .62f;
        arc.w = 1.35f;
    });
    arc(1, false, [&](Arc &arc) {
        arc.r = 68;
        arc.tx = .43f;
        arc.tz = -.18f;
        arc.spd = -.49f;
        arc.span = 4.7f;
        arc.a = .42f;
        arc.head = .72f;
        arc.mix = .1f;
        arc.w = 1.3f;
    });
    for (int j = 0; j < NRAY; j++) {
        ray(j, 99, j % 4 ? 103 : 111, j % 4 ? .1f : .31f);
    }
}

void Filament::nodeReady(int i)
{
    const float u = static_cast<float>(i) / N;
    const float g = pulse(u, st.p, .0042f);
    if (i < 72) {
        const float lat = -1.38f + 2.76f * (i + .5f) / 72;
        const float a = TAU * i / 12 + S.yaw;
        sph((97 + 3 * st.breath) * (1 + .036f * fast_cosf(a * 6)), a, lat);
        rX(.46f);
        rZ(-.19f);
        o.b = .77f + .88f * g;
        o.heat = .48f * g;
        o.mix = .66f + .24f * fast_sinf(2 * lat);
        o.xl = i + 12 < 72 ? i + 12 : -1;
        o.xa = .22f;
        o.seg = i == 71 ? .15f : .77f;
    } else {
        const float layer = (i - 72) / 16;
        const float v = static_cast<float>((i - 72) % 16) / 15;
        const float a = TAU * v - S.yaw * 1.35f + layer * .24f;
        const float r = 20 + 17 * layer + 2.6f * fast_cosf(a * 6);
        X = r * fast_cosf(a);
        Y = r * fast_sinf(a);
        Z = (layer - 1) * 11 + 3 * fast_sinf(a * 6);
        rX(.38f + .07f * layer);
        rZ(.16f);
        const float h = pulse(v, st.p * 1.58f + layer * .2f, .015f);
        o.b = 1.19f + .65f * h;
        o.heat = .4f + .53f * h;
        o.mix = .06f + .18f * layer;
        o.seg = i % 16 == 7 ? .24f : .91f;
        o.xl = i + 16 < N && i % 4 == 0 ? i + 16 : -1;
        o.xa = .34f;
        o.spoke = i % 8 == 0 ? .34f : 0;
    }
}

void Filament::preWaiting()
{
    st.p = fmodf(S.t * .28f, 1);
    st.gap = 23 + 4 * fast_sinf(S.t * 1.46f);
    T.core.r = 34;
    T.core.i = .75f;
    T.core.streak = .26f;
    arc(0, false, [&](Arc &arc) {
        arc.r = 110;
        arc.tx = 1.04f;
        arc.tz = -.26f;
        arc.spd = .56f;
        arc.span = 2.6f;
        arc.a = .49f;
        arc.head = .88f;
        arc.mix = .2f;
        arc.w = 1.37f;
    });
    arc(1, false, [&](Arc &arc) {
        arc.r = 119;
        arc.tx = 1.04f;
        arc.tz = -.26f;
        arc.spd = -.43f;
        arc.span = 2.2f;
        arc.a = .36f;
        arc.head = .71f;
        arc.mix = .91f;
        arc.w = 1.37f;
    });
}

void Filament::nodeWaiting(int i)
{
    const int side = i < 60 ? -1 : 1;
    const float v = static_cast<float>(i % 60) / 59;
    const float g = pulse(v, fmodf(st.p + (side == 1 ? .44f : 0), 1), .007f);
    const float a = deg(32) + v * deg(296) + S.yaw + .14f * side;
    const float r = 86 + 5 * fast_cosf(a * 6) + (side == 1 ? 7 : 0);
    X = r * fast_cosf(a);
    Y = r * fast_sinf(a);
    Z = 6 * fast_sinf(a * 3);
    rX(1.04f);
    Y += side * st.gap;
    Z += side * 15;
    rZ(-.27f);
    const float tip = maxf(0, 1 - minf(v, 1 - v) * 10);
    o.b = .92f + 1.06f * g + .55f * tip;
    o.heat = .71f * g + .32f * tip;
    o.s = .92f + .37f * g + .18f * tip;
    o.mix = side == 1 ? .87f : .1f;
    o.seg = i % 60 == 59 ? .1f : .91f;
    o.xl = i < 60 && (i % 7 == 0 || i == 59) ? i + 60 : -1;
    o.xa = .37f + .3f * tip;
    o.spoke = i % 14 == 0 ? .15f : 0;
}

void Filament::preIgnition()
{
    st.p = fmodf(S.t * .58f, 1);
    st.wave = .5f + .5f * fast_sinf(S.t * 3.1f);
    T.core.r = 40 + 6 * st.wave;
    T.core.i = .96f + .5f * st.wave;
    T.core.streak = .48f + .31f * st.wave;
    arc(0, false, [&](Arc &arc) {
        arc.r = 132;
        arc.tx = .81f;
        arc.tz = .7f;
        arc.spd = 1.45f;
        arc.span = 3.4f;
        arc.a = .65f;
        arc.head = 1.14f;
        arc.mix = .2f;
        arc.w = 1.8f;
    });
    arc(1, true, [&](Arc &arc) {
        arc.r = 109;
        arc.spd = -1.15f;
        arc.span = 1.02f;
        arc.a = .58f;
        arc.head = 1.03f;
        arc.mix = .68f;
        arc.w = 1.45f;
    });
    arc(2, false, [&](Arc &arc) {
        arc.r = 113 + 20 * st.wave;
        arc.a = .15f + .25f * st.wave;
        arc.tx = .64f;
        arc.tz = -.48f;
        arc.spd = .76f;
        arc.span = 3.8f;
        arc.head = .6f;
    });
    for (int j = 0; j < NRAY; j++) {
        ray(j, 98, 105 + 20 * h2(j, floorf(S.t * 5)), .13f + .44f * st.wave * h2(j, 3));
    }
}

void Filament::nodeIgnition(int i)
{
    const float u = static_cast<float>(i) / (N - 1);
    const float a = TAU * (u * 3.35f) + S.yaw + S.t * .31f;
    const float r = 8 + powf(u, .76f) * 102;
    const float g = pulse(u, st.p, .0022f) + .55f * pulse(u, fmodf(st.p + .45f, 1), .004f);
    X = r * fast_cosf(a);
    Y = r * fast_sinf(a);
    Z = lerp(-74, 55, 1 - u) + 12 * fast_sinf(a * 1.3f);
    rX(.75f);
    rY(-.54f);
    rZ(-.39f);
    o.b = .73f + 1.32f * g;
    o.s = .75f + .48f * g;
    o.heat = .78f * g;
    o.mix = u * .8f;
    o.seg = i < N - 1 ? .92f : 0;
    o.xl = i + 35 < N ? i + 35 : -1;
    o.xa = .12f;
    o.spoke = i % 14 == 0 ? .28f * g : 0;
}

void Filament::enterOta() { st.p = 0; }

void Filament::preOta()
{
    st.p += (inp.ota - st.p) * (1 - expf(-S.dt * 6.5f));
    const float q = st.p;
    T.core.r = 25 + 19 * q;
    T.core.i = .38f + 1 * q;
    T.core.streak = .14f + .5f * q;
    arc(0, false, [&](Arc &arc) {
        arc.r = 80 + 15 * q;
        arc.cy = -40;
        arc.cz = -12;
        arc.tx = 1.22f;
        arc.tz = -.34f;
        arc.spd = .63f;
        arc.a = .24f + .42f * q;
        arc.dash = .53f;
        arc.w = 1.28f;
    });
    arc(1, false, [&](Arc &arc) {
        arc.r = 80 + 15 * q;
        arc.cy = 40;
        arc.cz = 12;
        arc.tx = 1.22f;
        arc.tz = -.34f;
        arc.spd = .63f;
        arc.a = .28f + .48f * q;
        arc.dash = .63f;
        arc.w = 1.28f;
    });
    arc(2, true, [&](Arc &arc) {
        arc.r = 137;
        arc.spd = 1.2f;
        arc.span = .55f + 2.25f * q;
        arc.a = .34f + .35f * q;
        arc.head = .8f;
        arc.w = 1.33f;
    });
    beam(0, -29, -76, -8, 29, 76, 8, .15f + .17f * q);
}

void Filament::nodeOta(int i)
{
    const float u = static_cast<float>(i) / (N - 1);
    const float a = TAU * u * 4.55f + S.yaw + S.t * .46f;
    const float edge = sstep(u - .1f, u + .08f, st.p);
    const float g = pulse(u, fmodf(S.t * .56f, 1), .0026f);
    const float r = (53 + 18 * fast_sinf(PI * u)) * (.87f + .22f * st.p);
    X = r * fast_cosf(a);
    Y = lerp(71, -71, u);
    Z = r * fast_sinf(a);
    rX(.44f);
    rZ(-.36f);
    o.b = .46f + .64f * edge + g * (.28f + 1.06f * edge);
    o.heat = .22f * edge + .7f * g * edge;
    o.mix = .22f + .65f * edge;
    o.s = .76f + .33f * edge + .33f * g;
    o.seg = i < N - 1 ? .84f : 0;
    o.xl = i + 26 < N ? i + 26 : -1;
    o.xa = .19f + .12f * edge;
}

void Filament::preListening()
{
    st.open = 1 + .073f * fast_sinf(S.t * 1.63f);
    st.p = fmodf(S.t * .23f, 1);
    T.core.r = 47;
    T.core.i = .94f + .2f * fast_sinf(S.t * 1.66f);
    T.core.streak = .23f;
    arc(0, false, [&](Arc &arc) {
        arc.r = 125;
        arc.tx = .99f;
        arc.tz = .26f;
        arc.spd = .46f;
        arc.span = 4;
        arc.a = .35f;
        arc.head = .72f;
        arc.mix = .82f;
        arc.w = 1.35f;
    });
    arc(1, false, [&](Arc &arc) {
        arc.r = 134;
        arc.tx = 1.04f;
        arc.tz = -.43f;
        arc.spd = -.25f;
        arc.span = 2.7f;
        arc.a = .39f;
        arc.head = .76f;
        arc.mix = .2f;
        arc.w = 1.35f;
    });
}

void Filament::nodeListening(int i)
{
    const float u = static_cast<float>(i) / N;
    const float g = pulse(u, st.p, .005f);
    if (i < 84) {
        const float lat = -1.4f + 2.8f * (i + .5f) / 84;
        const float az = TAU * i / 12 + S.yaw;
        const float flutes = 1 + .13f * fast_cosf(az * 5 - lat * 2) * fast_cosf(lat);
        sph(97 * st.open * flutes, az, lat);
        rX(.62f);
        rY(.2f * fast_sinf(S.t * .35f));
        rZ(-.26f);
        o.b = .74f + .91f * g;
        o.heat = .52f * g;
        o.mix = .52f + .28f * fast_sinf(lat * 3);
        o.s = .83f + .36f * g;
        o.seg = i == 83 ? .17f : .75f;
        o.xl = i + 12 < 84 ? i + 12 : -1;
        o.xa = .24f;
    } else {
        const float layer = (i - 84) / 12;
        const float v = static_cast<float>((i - 84) % 12) / 11;
        const float a = TAU * v - S.yaw * .88f + layer * .28f;
        const float r = (28 + layer * 14) * st.open * (1 + .13f * fast_cosf(a * 6));
        X = r * fast_cosf(a);
        Y = r * fast_sinf(a);
        Z = (layer - 1) * 17 + 8 * fast_sinf(a * 3);
        rX(.63f);
        rZ(.2f);
        const float h = pulse(v, st.p + .21f * layer, .012f);
        o.b = 1.05f + .71f * h;
        o.heat = .44f + .48f * h;
        o.mix = .14f + .16f * layer;
        o.s = .94f + .24f * h;
        o.seg = i % 12 == 11 ? .4f : .9f;
        o.spoke = i % 6 == 0 ? .27f : 0;
    }
}

void Filament::enterUserSpeaking()
{
    st.a = 0;
    st.f = 0;
}

void Filament::preUserSpeaking()
{
    st.a += (inp.mic - st.a) * (1 - expf(-S.dt * 10));
    st.f = fmodf(st.f + S.dt * (.31f + .64f * st.a), 1);
    const float l = st.a;
    T.core.r = 33 + l * 18;
    T.core.i = .52f + 1.16f * l;
    T.core.streak = .15f + .58f * l;
    arc(0, false, [&](Arc &arc) {
        arc.r = 110 + 14 * l;
        arc.tx = 1.06f;
        arc.tz = -.35f;
        arc.spd = -1.32f;
        arc.span = 4.8f;
        arc.a = .23f + .41f * l;
        arc.head = .87f;
        arc.mix = .31f;
        arc.w = 1.55f;
    });
    arc(1, false, [&](Arc &arc) {
        arc.r = 133 + 11 * l;
        arc.tx = .91f;
        arc.tz = -.38f;
        arc.spd = 1.29f;
        arc.span = 3.4f;
        arc.a = .16f + .4f * l;
        arc.head = .86f;
        arc.mix = .62f;
        arc.w = 1.45f;
    });
    for (int j = 0; j < NRAY; j++) {
        ray(j, 95 + 13 * l, 108 + 22 * l, .24f * l * h2(j, 4));
    }
}

void Filament::nodeUserSpeaking(int i)
{
    const float l = st.a;
    const float u = static_cast<float>(i) / (N - 1);
    const float a = TAU * (u * 4.1f) - S.yaw * 1.2f;
    const float g = pulse(u, st.f, .0038f) + .82f * pulse(u, fmodf(st.f + .47f, 1), .0044f);
    const float r = 12 + (100 + 22 * l) * powf(1 - u, .91f + .37f * l) + 5 * fast_sinf(a * 3) * (1 - u);
    X = r * fast_cosf(a);
    Y = r * fast_sinf(a);
    Z = 62 - 90 * u + 12 * fast_sinf(a * 2) * (1 - u);
    rX(1.01f);
    rY(.36f);
    rZ(-.43f);
    o.b = .6f + .37f * l + (1.54f * l + .25f) * g;
    o.heat = .14f + .26f * u + .79f * l * g;
    o.mix = .14f + .73f * (1 - u);
    o.s = .77f + .27f * l + .4f * g;
    o.seg = i < N - 1 ? .89f : 0;
    o.xl = i % 3 == 0 && i + 29 < N ? i + 29 : -1;
    o.xa = .17f + .27f * l * g;
    o.spoke = i % 12 == 0 ? .21f * l : 0;
}

void Filament::preMuted()
{
    st.p = fmodf(S.t * .13f, 1);
    T.core.r = 34;
    T.core.i = .51f;
    T.core.streak = .26f;
    arc(0, false, [&](Arc &arc) {
        arc.r = 122;
        arc.tx = 1.2f;
        arc.tz = .27f;
        arc.spd = .41f;
        arc.span = 5.35f;
        arc.a = .39f;
        arc.head = .52f;
        arc.mix = .8f;
        arc.w = 1.36f;
    });
    arc(1, false, [&](Arc &arc) {
        arc.r = 130;
        arc.tx = 1.22f;
        arc.tz = -.29f;
        arc.spd = -.27f;
        arc.span = 5;
        arc.a = .33f;
        arc.head = .42f;
        arc.mix = .25f;
        arc.w = 1.25f;
    });
    arc(2, true, [&](Arc &arc) {
        arc.r = 158;
        arc.spd = .12f;
        arc.a = .17f;
        arc.dash = 1;
        arc.mix = .6f;
        arc.w = 1.1f;
    });
}

void Filament::nodeMuted(int i)
{
    const int band = i < 60 ? -1 : 1;
    const float v = static_cast<float>(i % 60) / 59;
    const float a = TAU * v + band * S.yaw;
    const float g = pulse(v, fmodf(st.p + (band > 0 ? .48f : 0), 1), .009f);
    const float r = (band > 0 ? 101 : 86) + 5 * fast_cosf(6 * a);
    X = r * fast_cosf(a);
    Y = r * fast_sinf(a);
    Z = band * 9 + 5 * fast_sinf(3 * a);
    rX(1.13f + band * .12f);
    rZ(.31f * band);
    o.b = .8f + .79f * g;
    o.heat = .37f * g;
    o.mix = band > 0 ? .12f : .71f;
    o.s = .86f + .32f * g;
    o.seg = i % 60 == 59 ? .25f : .92f;
    o.xl = i < 60 && i % 7 == 0 ? i + 60 : -1;
    o.xa = .22f + .23f * g;
}

void Filament::preDormant()
{
    st.b = .5f + .5f * fast_sinf(S.t * 1.36f);
    T.core.r = 30 + 9 * st.b;
    T.core.i = .71f + .47f * st.b;
    T.core.streak = .14f + .17f * st.b;
    arc(0, false, [&](Arc &arc) {
        arc.r = 63 + 4 * st.b;
        arc.tx = .84f;
        arc.tz = .21f;
        arc.spd = .22f;
        arc.span = 4.65f;
        arc.a = .36f + .12f * st.b;
        arc.head = .64f;
        arc.mix = .45f;
        arc.w = 1.28f;
    });
    arc(1, false, [&](Arc &arc) {
        arc.r = 74 + 5 * st.b;
        arc.tx = 1.07f;
        arc.tz = -.6f;
        arc.spd = -.19f;
        arc.span = 3.4f;
        arc.a = .28f + .09f * st.b;
        arc.head = .55f;
        arc.mix = .25f;
        arc.w = 1.13f;
    });
}

void Filament::nodeDormant(int i)
{
    const float u = static_cast<float>(i) / N;
    const float a = TAU * i / 12 + S.yaw;
    const float p = -1.38f + 2.76f * u;
    const float g = pulse(u, fmodf(S.t * .12f, 1), .007f);
    sph((42 + 8 * st.b) * (1 + .065f * fast_cosf(5 * a)), a, p);
    rX(.37f);
    rZ(-.23f);
    o.b = .52f + .27f * st.b + .44f * g;
    o.heat = .19f + .18f * st.b + .19f * g;
    o.s = .72f + .21f * st.b;
    o.mix = .19f + .58f * u;
    o.seg = i < N - 1 ? .69f : 0;
    o.xl = i + 12 < N ? i + 12 : -1;
    o.xa = .16f + .09f * st.b;
}

void Filament::preDesktop()
{
    st.err = 1 - phaseAt(inp.errorAt, .88f);
    st.ack = 1 - phaseAt(inp.ackAt, .92f);
    st.p = fmodf(S.t * .41f, 1);
    const float e = st.err;
    const float g = st.ack;
    T.core.r = 39 + 10 * g;
    T.core.i = .79f + .65f * g + .38f * e;
    T.core.streak = .24f + .34f * g + .32f * e;
    arc(0, false, [&](Arc &arc) {
        arc.r = 119;
        arc.tx = .79f;
        arc.tz = .58f;
        arc.spd = .78f;
        arc.span = 5.14f;
        arc.a = .49f;
        arc.head = .91f;
        arc.mix = .65f;
        arc.w = 1.4f;
    });
    arc(1, false, [&](Arc &arc) {
        arc.r = 129;
        arc.tx = -.98f;
        arc.tz = -.55f;
        arc.spd = -.65f;
        arc.span = 4.5f;
        arc.a = .42f;
        arc.head = .8f;
        arc.mix = .1f;
        arc.w = 1.4f;
    });
    arc(2, true, [&](Arc &arc) {
        arc.r = 150;
        arc.spd = .12f;
        arc.a = .36f;
        arc.dash = .95f;
        arc.mix = .35f;
        arc.w = 1.25f;
    });
    arc(3, true, [&](Arc &arc) {
        arc.r = 102 + 64 * (1 - g);
        arc.a = g * .81f;
        arc.span = TAU;
        arc.head = 0;
        arc.w = 1.8f;
        arc.mix = 0;
        arc.rate = 22;
    });
    for (int j = 0; j < NRAY; j++) {
        ray(j, j % 6 == 0 ? 122 : 128, j % 6 == 0 ? 146 : 134, (j % 6 == 0 ? .63f : .26f) + .23f * g);
    }
}

void Filament::nodeDesktop(int i)
{
    const float u = static_cast<float>(i) / N;
    const float g = pulse(u, st.p, .006f);
    const float e = st.err;
    const float v = i < 48 ? static_cast<float>(i) / 47 : static_cast<float>((i - 48) % 36) / 35;
    const float shard = floorf(v * 4);
    const float gap = e * (20 + 9 * h2(shard, 1));
    if (i < 48) {
        const float a = TAU * i / 12 + S.yaw;
        const float lat = -1.29f + 2.58f * v;
        sph(60 + gap, a, lat);
        rX(.48f);
        rZ(-.3f);
        o.seg = i == 47 ? .16f : .71f;
        o.xl = i + 12 < 48 ? i + 12 : -1;
        o.xa = .29f;
        o.mix = .63f;
    } else {
        const int band = i < 84 ? -1 : 1;
        const float a = TAU * v + band * S.yaw;
        const float r = (band > 0 ? 99 : 87) + gap + 4 * fast_cosf(a * 4);
        X = r * fast_cosf(a);
        Y = r * fast_sinf(a);
        Z = 9 * fast_sinf(a * 2) + gap * .5f;
        rX(1.03f + band * .18f);
        rZ(band * .57f);
        o.seg = (i - 48) % 36 == 35 ? .18f : .9f;
        o.xl = i < 84 && i % 6 == 0 ? i + 36 : -1;
        o.xa = .28f;
        o.mix = band > 0 ? .07f : .31f;
    }
    o.seg *= 1 - e * .78f;
    o.b = .84f + .94f * g + .65f * st.ack + .55f * e;
    o.heat = .47f * g + .48f * st.ack;
    o.s = .81f + .37f * g;
    o.spoke = i % 12 == 0 ? .21f : 0;
}

} // namespace filament
