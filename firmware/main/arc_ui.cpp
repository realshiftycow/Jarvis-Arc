#include "arc.h"
#include "arc_gfx.h"
#include "arc_util.h"
#include "bsp/esp-bsp.h"
#include "bsp_board_extra.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <new>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "src/misc/lv_area_private.h"

namespace {

constexpr const char *TAG = "arc_ui";
constexpr int Size = ARC_GFX_SIZE, Center = ARC_GFX_CENTER;
constexpr int Touch = 54, TextRadius = 166, HomeTouchRadius = 96;
constexpr int GaugeInnerRadius = TextRadius - Touch;
constexpr int HomeSubtitleY = 266;
constexpr int VoiceWhisperY = 304, OvertakeWhisperY = 293, OvertakeSubtitleY = 311;
// At y=16 the bezel chord is over 110 px wide. The HUD status hitbox starts at y=28.
constexpr int TurnWidth = 60, TurnHeight = 8, TurnTop = 16;
constexpr uint32_t FrameMs = 33, CalmMs = 100;
constexpr int64_t TextRefreshUs = 150000, OverlayUs = 4000000, VolumeRippleUs = 750000;
constexpr int64_t CoreWarmupUs = 2000000;
constexpr uint32_t DimLeadMs = 10000;
constexpr uint8_t DimBrightness = 15, PrefStep = 10;
constexpr uint16_t AutoSleepOptions[] = {0, 30, 60, 120, 300};
constexpr uint32_t Black = 0x000000, White = 0xdbf4ff, Subtle = 0xb6c8d2, Steel = 0x8eabbc;
constexpr uint32_t Cyan = 0x20dbff, Blue = 0x3180ff, Gold = 0xffb337, Mint = 0x19f2a4;
constexpr uint32_t Amber = 0xffa32b, Red = 0xff395c, Violet = 0xb268ff;

constexpr const char *BackText = "BACK";
constexpr const char *SleepText = "SLEEP";
constexpr const char *AbortText = "ABORT";
constexpr const char *RetryText = "RETRY";
constexpr const char *VoiceText = "VOICE";
constexpr const char *StartText = "START";
constexpr const char *EndText = "END";
constexpr const char *MuteText = "MUTE";
constexpr const char *UnmuteText = "UNMUTE";
constexpr const char *FallbackPersonality = "Jarvis";
constexpr const char *FallbackPc = "Windows PC";
constexpr const char *ProcessingText = "PROCESSING";

enum class Action {
    Surface,
    Status,
    Controls,
    Details,
    Back,
    HomePrimary,
    Sleep,
    VoicePrimary,
    End,
    Abort,
    VolumeUp,
    VolumeDown,
    BrightnessUp,
    BrightnessDown,
    AutoSleep,
    Pair,
};

enum class Drag { None, Volume, Brightness };

struct Label {
    lv_obj_t *obj = nullptr;
    char text[120] = {};
    char sanitized[sizeof(text)] = {};
    uint32_t color = 0;
};

struct Button {
    lv_obj_t *obj;
    Label text, sub;
    ArcButtonMark mark;
    ArcView view;
    Action action;
    bool overlay;
};

struct Whisper {
    Label title, subtitle;
};

struct Overlay {
    lv_obj_t *obj;
    Whisper copy;
    Button *vol, *right, *primary, *end, *abort;
};

struct Ui {
    lv_obj_t *image;
    lv_image_dsc_t descriptor;
    lv_obj_t *pages[5];
    lv_obj_t *turn_indicator;
    lv_obj_t *home_normal;
    lv_obj_t *home_ota;
    Whisper home, overtake;
    Label voice, ota_title, ota_value, ota_detail;
    Button *hud_status, *hud_primary, *hud_sleep;
    Overlay voice_overlay, overtake_overlay;
    Label controls_title, speaker_label, brightness_label, volume, brightness;
    Button *auto_sleep, *pair, *sleep_now;
    Label details_title, details_node, wifi_reading, details_keys[ARC_GFX_TELEMETRY_ROWS], rows[ARC_GFX_TELEMETRY_ROWS];
    Button buttons[24];
    unsigned button_count;
    arc_prefs_t prefs;
    arc_telemetry_t snap;
    lv_timer_t *timer;
    ArcView view = ArcView::Hud;
    ArcView details_back = ArcView::Hud;
    ArcScene scene = ArcScene::Ready;
    Drag drag = Drag::None;
    bool drag_changed;
    arc_voice_turn_t voice_turn = ARC_VOICE_TURN_IDLE;
    float turn_mic;
    int64_t turn_frame_at;
    bool dimmed;
    bool refresh;
    bool ota;
    uint32_t call_seq;
    uint32_t drawn_completion_seq, shown_completion_seq;
    int64_t overlay_until;
    int64_t volume_changed_at;
    int64_t text_refresh_at;
    int64_t core_sample_after_us;
    int64_t refresh_started_us, wait_started_us;
    uint32_t refresh_avg_us, wait_avg_us, refresh_wait_us;
};

Ui *ui;
std::atomic_bool sleeping;
std::atomic<int32_t> lvgl_core{-1};
std::atomic<uint32_t> refresh_ms_x10, flush_wait_ms_x10;

void on_display_timing(lv_event_t *event)
{
    const int64_t now = esp_timer_get_time();
    switch (lv_event_get_code(event)) {
    case LV_EVENT_REFR_START:
        ui->refresh_started_us = now;
        ui->refresh_wait_us = 0;
        break;
    case LV_EVENT_FLUSH_WAIT_START:
        ui->wait_started_us = now;
        break;
    case LV_EVENT_FLUSH_WAIT_FINISH:
        if (ui->refresh_started_us && ui->wait_started_us) {
            ui->refresh_wait_us += static_cast<uint32_t>(now - ui->wait_started_us);
        }
        ui->wait_started_us = 0;
        break;
    case LV_EVENT_REFR_READY: {
        if (ui->drawn_completion_seq != ui->shown_completion_seq) {
            ui->shown_completion_seq = ui->drawn_completion_seq;
            arc_state_mark_overtake_completion_shown(ui->shown_completion_seq);
        }
        if (!ui->refresh_started_us) break;
        const auto elapsed = static_cast<uint32_t>(now - ui->refresh_started_us);
        const auto wait = ui->refresh_wait_us;
        const bool first = ui->refresh_avg_us == 0;
        ui->refresh_avg_us = first ? elapsed : (15 * ui->refresh_avg_us + elapsed) / 16;
        ui->wait_avg_us = first ? wait : (15 * ui->wait_avg_us + wait) / 16;
        refresh_ms_x10.store((ui->refresh_avg_us + 50) / 100, std::memory_order_relaxed);
        flush_wait_ms_x10.store((ui->wait_avg_us + 50) / 100, std::memory_order_relaxed);
        ui->refresh_started_us = 0;
        break;
    }
    default:
        break;
    }
}

void on_overtake_title_drawn(lv_event_t *)
{
    // The title only draws when the Overtake page is visible and its overlay is closed.
    if (ui->view == ArcView::Overtake && ui->scene == ArcScene::Complete) {
        ui->drawn_completion_seq = ui->snap.overtake_completion_seq;
    }
}

bool get_mission_glyph(const lv_font_t *font, lv_font_glyph_dsc_t *glyph, uint32_t letter, uint32_t next)
{
    // Raise Montserrat's period to the midpoint when the original font lacks a middle dot.
    constexpr uint32_t middle_dot = 0x00b7;
    if (letter != middle_dot) return lv_font_get_glyph_dsc_fmt_txt(font, glyph, letter, next);
    if (!lv_font_get_glyph_dsc_fmt_txt(font, glyph, '.', 0)) return false;
    glyph->ofs_y += font->x_height / 2;
    return true;
}

const lv_font_t *mission_font(const lv_font_t &base)
{
    const auto with_middle_dot = [](lv_font_t font) {
        font.get_glyph_dsc = get_mission_glyph;
        return font;
    };
    static const lv_font_t fonts[] = {
        with_middle_dot(lv_font_montserrat_12), with_middle_dot(lv_font_montserrat_14),
        with_middle_dot(lv_font_montserrat_16), with_middle_dot(lv_font_montserrat_22),
        with_middle_dot(lv_font_montserrat_28), with_middle_dot(lv_font_montserrat_32),
    };
    if (&base == &lv_font_montserrat_12) return &fonts[0];
    if (&base == &lv_font_montserrat_14) return &fonts[1];
    if (&base == &lv_font_montserrat_16) return &fonts[2];
    if (&base == &lv_font_montserrat_22) return &fonts[3];
    if (&base == &lv_font_montserrat_28) return &fonts[4];
    return &fonts[5];
}

void label_color(Label &label, uint32_t color)
{
    if (label.color == color) return;
    label.color = color;
    lv_obj_set_style_text_color(label.obj, lv_color_hex(color), 0);
}

void set_label(Label &label, const char *text)
{
    char display[sizeof(label.text)];
    arc_sanitize_text(display, sizeof(display), reinterpret_cast<const uint8_t *>(text), std::strlen(text));
    if (std::strcmp(display, label.sanitized) == 0) return;
    std::strcpy(label.sanitized, display);
    const auto *font = lv_obj_get_style_text_font(label.obj, LV_PART_MAIN);
    const int spacing = lv_obj_get_style_text_letter_space(label.obj, LV_PART_MAIN);
    const int width = lv_obj_get_style_width(label.obj, LV_PART_MAIN);
    const auto text_width = [font, spacing](const char *value) {
        lv_point_t size;
        lv_text_get_size(&size, value, font, spacing, 0, LV_COORD_MAX, LV_TEXT_FLAG_EXPAND);
        return size.x;
    };
    if (text_width(display) > width) {
        constexpr char dots[] = "...";
        const int room = width - text_width(dots) - spacing;
        size_t len = std::strlen(display);
        do {
            do {
                --len;
            } while (len && (static_cast<uint8_t>(display[len]) & 0xc0) == 0x80);
            display[len] = '\0';
        } while (len && (len + sizeof(dots) > sizeof(display) || text_width(display) > room));
        std::memcpy(display + len, dots, sizeof(dots));
    }
    if (std::strcmp(display, label.text) != 0) {
        std::strcpy(label.text, display);
        lv_label_set_text_static(label.obj, label.text);
    }
}

lv_obj_t *surface(lv_obj_t *parent)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_size(obj, Size, Size);
    lv_obj_set_scrollable(obj, false);
    lv_obj_set_clickable(obj, false);
    return obj;
}

void draw_turn_indicator(lv_event_t *event)
{
    auto *obj = lv_event_get_target_obj(event);
    auto *layer = lv_event_get_layer(event);
    lv_area_t box;
    lv_obj_get_coords(obj, &box);
    const auto rect = [&](int x, int y, int w, int h, uint32_t color, lv_opa_t opacity) {
        lv_draw_rect_dsc_t dsc;
        lv_draw_rect_dsc_init(&dsc);
        dsc.bg_color = lv_color_hex(color);
        dsc.bg_opa = opacity;
        dsc.radius = LV_RADIUS_CIRCLE;
        const lv_area_t area{box.x1 + x, box.y1 + y, box.x1 + x + w - 1, box.y1 + y + h - 1};
        lv_draw_rect(layer, &dsc, &area);
    };

    if (ui->voice_turn == ARC_VOICE_TURN_HEARING) {
        constexpr int width = 3, pitch = 9;
        constexpr int64_t wave_us = 500000;
        constexpr float profile[] = {.45f, .76f, 1, .76f, .45f};
        const float phase = static_cast<float>(ui->turn_frame_at % wave_us) * (6.2831853f / wave_us);
        for (int i = 0; i < static_cast<int>(std::size(profile)); ++i) {
            const float p = profile[i];
            const float wave = .8f + .2f * sinf(phase + i * 1.4f);
            const int height = static_cast<int>(lroundf(2 + p * (2 + 4 * ui->turn_mic * wave)));
            rect((TurnWidth - width) / 2 + (i - 2) * pitch, (TurnHeight - height) / 2,
                 width, height, i == 2 ? Cyan : Mint, LV_OPA_COVER);
        }
    } else if (ui->voice_turn == ARC_VOICE_TURN_PROCESSING) {
        constexpr int width = 10, height = 6, lights = 3;
        constexpr int64_t sweep_us = 1050000;
        for (int i = 0; i < lights; ++i) {
            const float p = static_cast<float>((ui->turn_frame_at + i * (sweep_us / lights)) % sweep_us) / sweep_us;
            const float edge_gain = std::min({1.0f, p * 8, (1 - p) * 8});
            const auto opacity = static_cast<lv_opa_t>(static_cast<float>(LV_OPA_COVER) * edge_gain);
            const int x = static_cast<int>(lroundf(p * (TurnWidth - width)));
            rect(x, (TurnHeight - height) / 2, width, height, Cyan, opacity / 3);
            rect(x + 2, TurnHeight / 2 - 1, width - 4, 2, White, opacity);
        }
    }
}

void update_turn_indicator(const arc_telemetry_t &s, int64_t now)
{
    const bool visible = s.voice_turn != ARC_VOICE_TURN_IDLE && s.voice_state != ARC_VOICE_SPEAKING &&
                         !s.voice_muted && arc_voice_is_live(&s) && !s.ota_active &&
                         !arc_ui_is_sleeping() && !arc_state_is_standby();
    lv_obj_set_hidden(ui->turn_indicator, !visible);
    if (!visible) {
        ui->turn_mic = 0;
        return;
    }
    if (s.voice_turn == ARC_VOICE_TURN_HEARING) {
        arc_voice_levels_t levels;
        arc_state_get_voice_levels(&levels);
        const float target = std::min(1.0f, levels.mic_rms / 1000.0f);
        const float dt = std::clamp((now - ui->turn_frame_at) * 1e-6f, .0f, .10f);
        ui->turn_mic += (target - ui->turn_mic) * (1 - expf(-dt * (target > ui->turn_mic ? 24 : 12)));
    } else {
        ui->turn_mic = 0;
    }
    ui->turn_frame_at = now;
    lv_obj_invalidate(ui->turn_indicator);
}

void make_label(Label &label, lv_obj_t *parent, int x, int center_y, int width, const lv_font_t &font,
                uint32_t color = White, lv_text_align_t align = LV_TEXT_ALIGN_CENTER, int spacing = 0)
{
    label.obj = lv_label_create(parent);
    lv_obj_remove_style_all(label.obj);
    lv_obj_set_clickable(label.obj, false);
    lv_obj_set_style_text_font(label.obj, mission_font(font), 0);
    lv_obj_set_style_text_align(label.obj, align, 0);
    lv_obj_set_style_text_letter_space(label.obj, spacing, 0);
    label_color(label, color);
    lv_obj_set_pos(label.obj, x, center_y - font.line_height / 2);
    lv_obj_set_size(label.obj, width, font.line_height);
    lv_label_set_long_mode(label.obj, LV_LABEL_LONG_MODE_CLIP);
    lv_label_set_text_static(label.obj, label.text);
}

void centered(Label &label, lv_obj_t *parent, int x, int y, const lv_font_t &font, uint32_t color = White,
              int spacing = 0, int width = 0, int radius = TextRadius)
{
    if (!width) width = arc_gfx_chord_width(y, font.line_height, radius);
    make_label(label, parent, x - width / 2, y, width, font, color, LV_TEXT_ALIGN_CENTER, spacing);
}

void make_whisper(Whisper &w, lv_obj_t *parent, int y, int subtitle_y)
{
    centered(w.title, parent, Center, y, lv_font_montserrat_16, Cyan, 3);
    centered(w.subtitle, parent, Center, subtitle_y, lv_font_montserrat_12, Subtle);
}

uint32_t button_text_color(const Button &button)
{
    const lv_color_t c = lv_color_hex(button.mark.color);
    return lv_color_to_u32(button.mark.enabled ? lv_color_lighten(c, LV_OPA_30) : lv_color_darken(c, LV_OPA_50)) &
           0xffffff;
}

void update_button(Button &button, const char *text, uint32_t color, bool enabled = true)
{
    button.mark.color = color;
    if (button.mark.enabled != enabled) {
        button.mark.enabled = enabled;
        if (enabled)
            lv_obj_remove_state(button.obj, LV_STATE_DISABLED);
        else
            lv_obj_add_state(button.obj, LV_STATE_DISABLED);
    }
    label_color(button.text, button_text_color(button));
    set_label(button.text, text);
}

void on_action(lv_event_t *event);

Button *make_button(lv_obj_t *parent, ArcView view, Action action, const char *text, int x, int y, int width,
                    ArcMark mark, uint32_t color, bool primary = false, bool overlay = false, bool sub = false)
{
    Button &button = ui->buttons[ui->button_count++];
    button.view = view;
    button.action = action;
    button.overlay = overlay;
    button.mark = {static_cast<int16_t>(x), static_cast<int16_t>(y), static_cast<int16_t>(width), mark, true, color};
    button.obj = lv_obj_create(parent);
    lv_obj_remove_style_all(button.obj);
    const bool side_dock = mark == ArcMark::Dock && x != Center;
    const int subtitle_height = lv_font_montserrat_12.line_height;
    const int touch_top = side_dock ? HomeSubtitleY - subtitle_height / 2 + subtitle_height : y - Touch / 2;
    lv_obj_set_pos(button.obj, x - width / 2, touch_top);
    lv_obj_set_size(button.obj, width, Touch);
    lv_obj_set_scrollable(button.obj, false);
    lv_obj_set_clickable(button.obj, true);
    lv_obj_set_style_bg_color(button.obj, lv_color_hex(Cyan), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(button.obj, LV_OPA_10, LV_STATE_PRESSED);
    lv_obj_add_event_cb(button.obj, on_action, LV_EVENT_SHORT_CLICKED, &button);
    const lv_font_t &font = mark == ArcMark::Endpoint ? lv_font_montserrat_22
                            : primary                 ? lv_font_montserrat_14
                                                      : lv_font_montserrat_12;
    const int offset = sub ? -7 : side_dock ? 7 : 0;
    centered(button.text, button.obj, width / 2, y - touch_top + offset, font, button_text_color(button),
             mark == ArcMark::Endpoint ? 0 : 1, width - 4);
    set_label(button.text, text);
    if (sub) centered(button.sub, button.obj, width / 2, Touch / 2 + 11, lv_font_montserrat_12, Subtle, 0, width - 4);
    return &button;
}

ArcView main_view(const arc_telemetry_t &s)
{
    if (s.ota_active) return ArcView::Hud;
    if (s.overtake_state == ARC_OVERTAKE_PAIRED) return ArcView::Overtake;
    const bool system_busy = !s.provisioned || s.wifi_state != ARC_WIFI_CONNECTED || s.wg_state != ARC_WG_UP ||
                             s.overtake_state == ARC_OVERTAKE_ERROR || arc_overtake_is_active(&s);
    return !system_busy && arc_voice_is_live(&s) ? ArcView::Voice : ArcView::Hud;
}

bool can_sleep(const arc_telemetry_t &s) { return !s.ota_active && !arc_overtake_is_active(&s); }

const char *time_source(arc_time_source_t time)
{
    if (time == ARC_TIME_NTP) return "NTP";
    if (time == ARC_TIME_RTC) return "RTC";
    return "NONE";
}
const char *wg_label(arc_wg_state_t state)
{
    switch (state) {
    case ARC_WG_UP:
        return "UP";
    case ARC_WG_HANDSHAKING:
        return "SYNC";
    case ARC_WG_FAILED:
        return "FAIL";
    default:
        return "DOWN";
    }
}
const char *ble_label(arc_ble_state_t state)
{
    switch (state) {
    case ARC_BLE_CONNECTED:
        return "LINKED";
    case ARC_BLE_WAKING:
        return "WAKING";
    case ARC_BLE_PAIRING:
        return "PAIRING";
    default:
        return "IDLE";
    }
}
const char *overtake_label(arc_overtake_state_t state)
{
    switch (state) {
    case ARC_OVERTAKE_PAIRED:
        return "PAIRED";
    case ARC_OVERTAKE_LAUNCHING:
        return "USB START";
    case ARC_OVERTAKE_WAITING:
        return "WAIT START";
    case ARC_OVERTAKE_CONNECTING:
        return "CONNECT";
    case ARC_OVERTAKE_ERROR:
        return "ERROR";
    default:
        return "IDLE";
    }
}
const char *voice_label(const arc_telemetry_t &s)
{
    if (s.voice_state == ARC_VOICE_ERROR) return "VOICE FAULT";
    if (s.voice_muted) return "MUTED";
    switch (s.voice_state) {
    case ARC_VOICE_LISTENING:
        return "LISTENING";
    case ARC_VOICE_SPEAKING:
        return "J.A.R.V.I.S.";
    case ARC_VOICE_DESKTOP:
        return "DESKTOP";
    case ARC_VOICE_SLEEPING:
        return "DORMANT";
    case ARC_VOICE_IDLE:
        return "IDLE";
    case ARC_VOICE_RECONNECTING:
        return "RECONNECTING";
    case ARC_VOICE_WAKING:
        return "WAKING";
    case ARC_VOICE_SWITCHING:
        return "SWITCHING";
    default:
        return "LINKING";
    }
}
const char *mic_status(const arc_telemetry_t &s)
{
    if (!arc_voice_is_live(&s)) return s.voice_paused ? "PAUSED" : "OFF";
    return s.voice_muted ? "MUTED" : s.voice_aec_active ? "AEC" : "MIC";
}
const char *personality(const arc_telemetry_t &s)
{
    return s.voice_personality[0] ? s.voice_personality : FallbackPersonality;
}
const char *pc_label(const arc_telemetry_t &s) { return s.overtake_pc_label[0] ? s.overtake_pc_label : FallbackPc; }
bool voice_needs_start(const arc_telemetry_t &s)
{
    return s.voice_state == ARC_VOICE_IDLE || s.voice_state == ARC_VOICE_SLEEPING || s.voice_state == ARC_VOICE_ERROR ||
           !arc_voice_is_live(&s);
}

const char *active_overtake_note(const arc_telemetry_t &s)
{
    const auto status = s.overtake_agent_status;
    return status == ARC_AGENT_THINKING || status == ARC_AGENT_RUNNING || status == ARC_AGENT_RETRYING
               ? s.overtake_agent_note : "";
}

void update_overlay(const arc_telemetry_t &s, ArcScene scene)
{
    const bool overtake = ui->view == ArcView::Overtake;
    const bool live = arc_voice_is_live(&s);
    Overlay &o = overtake ? ui->overtake_overlay : ui->voice_overlay;
    char buf[128];
    std::snprintf(buf, sizeof(buf), "VOL %u%%", unsigned(ui->prefs.volume));
    set_label(o.vol->text, buf);
    set_label(o.copy.title, overtake ? "OVERTAKE LIVE" : voice_label(s));
    label_color(o.copy.title, overtake ? Mint : arc_gfx_accent(scene));
    if (overtake) {
        std::snprintf(buf, sizeof(buf), "%s · %s · %s", mic_status(s), personality(s), pc_label(s));
    } else {
        std::snprintf(buf, sizeof(buf), "%s · %s", personality(s), mic_status(s));
        update_button(*o.right, SleepText, Gold, can_sleep(s));
    }
    const char *note = overtake ? active_overtake_note(s) : "";
    set_label(o.copy.subtitle, *note ? note
                              : overtake && scene == ArcScene::Paired && s.voice_turn == ARC_VOICE_TURN_PROCESSING
                                  ? ProcessingText : buf);
    const bool voice_visible = !overtake || live;
    lv_obj_set_hidden(o.primary->obj, !voice_visible);
    lv_obj_set_hidden(o.end->obj, !voice_visible);
    const bool start = !overtake && voice_needs_start(s);
    update_button(*o.primary,
                  start           ? StartText
                  : s.voice_muted ? UnmuteText
                                  : MuteText,
                  s.voice_muted ? Violet : Cyan, s.voice_configured && (!start || arc_voice_can_start(&s)));
}

void update_home(const arc_telemetry_t &s, ArcScene scene)
{
    if (s.ota_active) {
        char percent[8];
        std::snprintf(percent, sizeof(percent), "%u%%", unsigned(s.ota_percent));
        set_label(ui->ota_value, percent);
        set_label(ui->ota_detail, s.ota_detail[0] ? s.ota_detail : "Wireless OTA");
        return;
    }

    char battery[16], status[48], detail[128];
    const char *headline = "READY", *subtitle = detail;
    detail[0] = 0;
    if (s.battery_ready) {
        std::snprintf(battery, sizeof(battery), "%s%u%%", s.battery_ma > 0 ? "+" : "", unsigned(s.battery_percent));
    } else {
        std::snprintf(battery, sizeof(battery), "%s", s.battery_present ? "INIT" : "PWR");
    }
    std::snprintf(status, sizeof(status), "%s · USB · WG · VCE", battery);
    set_label(ui->hud_status->text, status);
    switch (scene) {
    case ArcScene::Wifi:
        headline = "WIFI SYNC";
        std::snprintf(detail, sizeof(detail), "%s %s", s.ble_state == ARC_BLE_OFF ? "Joining" : "BLE · Waking",
                      s.wifi_ssid[0] ? s.wifi_ssid : "hotspot");
        break;
    case ArcScene::Tunnel:
        headline = "WG SYNC";
        std::snprintf(detail, sizeof(detail), "%s · %s", time_source(s.time_source), s.wifi_ip);
        break;
    case ArcScene::Waiting:
        headline = "OVERTAKE WAIT";
        subtitle = "Awaiting Jarvis start";
        break;
    case ArcScene::Ignition:
        headline = "LAUNCHING";
        std::snprintf(detail, sizeof(detail), "Try %u · %s", unsigned(s.overtake_attempt), s.overtake_stage);
        break;
    case ArcScene::Fault:
        if (!s.provisioned) {
            headline = "NO CONFIG";
            subtitle = s.boot_error[0] ? s.boot_error : "Provision badge";
        } else if (s.overtake_state == ARC_OVERTAKE_ERROR) {
            headline = "OVERTAKE ERROR";
            subtitle = s.overtake_last_error[0] ? s.overtake_last_error : "Desktop launch failed";
        } else if (s.wifi_state == ARC_WIFI_FAILED) {
            headline = "WIFI ERR";
            subtitle = "Hotspot unreachable";
        } else if (s.wg_state == ARC_WG_FAILED) {
            headline = "WG FAIL";
            subtitle = "Handshake timeout";
        } else {
            headline = "VOICE ERR";
            subtitle = s.voice_detail[0] ? s.voice_detail : "Voice link fault";
        }
        break;
    default:
        std::snprintf(detail, sizeof(detail), "%s · %s", s.node,
                      s.voice_paused            ? "Warm standby"
                      : arc_voice_can_start(&s) ? "Tap VOICE or BOOT"
                                                : "System online");
        if (s.boot_error[0]) subtitle = s.boot_error;
        break;
    }
    set_label(ui->home.title, headline);
    label_color(ui->home.title, arc_gfx_accent(scene));
    set_label(ui->home.subtitle, subtitle);
    const bool active = arc_overtake_is_active(&s);
    const bool fault = scene == ArcScene::Fault;
    update_button(*ui->hud_primary,
                  active  ? AbortText
                  : fault ? RetryText
                          : VoiceText,
                  active  ? Amber
                  : fault ? Red
                          : Cyan,
                  active || fault || arc_voice_can_start(&s));
    lv_obj_set_hidden(ui->hud_sleep->obj, !can_sleep(s));
}

void update_overtake(const arc_telemetry_t &s, ArcScene scene)
{
    char detail[128] = {};
    const char *title = "PAIRED";
    const char *subtitle = detail;
    const char *note = s.overtake_agent_note;
    switch (scene) {
    case ArcScene::Screenshot:
        title = "SCREENSHOT";
        if (!s.overtake_call_in_flight && s.overtake_last_rx_bytes) {
            std::snprintf(detail, sizeof(detail), "%.1f KB · %lu ms", s.overtake_last_rx_bytes / 1024.0,
                          static_cast<unsigned long>(s.overtake_last_rtt_ms));
        } else {
            subtitle = "Capturing";
        }
        break;
    case ArcScene::Click:
        title = "CLICK";
        subtitle = s.overtake_tool_arg;
        break;
    case ArcScene::Type:
        title = "TYPE";
        subtitle = s.overtake_tool_arg;
        break;
    case ArcScene::Shortcut:
        title = "SHORTCUT";
        subtitle = s.overtake_tool_arg;
        break;
    case ArcScene::PowerShell:
        title = "POWERSHELL";
        subtitle = s.overtake_tool_arg;
        break;
    case ArcScene::Scroll:
        title = s.overtake_scroll_dir < 0 ? "SCROLL UP" : s.overtake_scroll_dir > 0 ? "SCROLL DOWN" : "SCROLL";
        subtitle = s.overtake_tool_arg;
        break;
    case ArcScene::AppLaunch:
        title = "LAUNCH";
        subtitle = s.overtake_tool_arg;
        break;
    case ArcScene::Desktop:
        title = "DIRECT";
        subtitle = note[0] ? note : "Voice -> Windows";
        break;
    case ArcScene::Speaking:
        title = "JARVIS";
        break;
    case ArcScene::Fault:
        title = s.overtake_agent_status == ARC_AGENT_RETRYING     ? "RETRYING"
                : s.overtake_agent_status == ARC_AGENT_CANCELLED ? "CANCELLED"
                : s.overtake_agent_status == ARC_AGENT_FAILED    ? "FAILED"
                                                                 : "FAULT";
        subtitle = s.overtake_last_error;
        if (note[0] && (s.overtake_agent_status == ARC_AGENT_RETRYING ||
                        s.overtake_agent_status == ARC_AGENT_CANCELLED ||
                        s.overtake_agent_status == ARC_AGENT_FAILED)) {
            subtitle = note;
        }
        if (!*subtitle && s.voice_state == ARC_VOICE_ERROR) subtitle = s.voice_detail;
        break;
    case ArcScene::Complete:
        title = "COMPLETE";
        if (note[0])
            subtitle = note;
        else
            std::snprintf(detail, sizeof(detail), "%u steps", unsigned(s.overtake_agent_step));
        break;
    case ArcScene::Thinking:
        title = s.overtake_call_in_flight && s.overtake_tool_label[0] ? s.overtake_tool_label : "THINKING";
        if (note[0])
            subtitle = note;
        else if (s.overtake_agent_step) {
            std::snprintf(detail, sizeof(detail), "Step %u", unsigned(s.overtake_agent_step));
        }
        break;
    default:
        if (!arc_voice_is_live(&s)) {
            subtitle = s.voice_paused            ? "Voice paused - press BOOT"
                       : arc_voice_can_start(&s) ? "Voice off - press BOOT"
                                                 : "Voice off";
        } else if (s.voice_muted) {
            subtitle = "Voice muted - press BOOT";
        } else if (s.voice_turn == ARC_VOICE_TURN_PROCESSING) {
            subtitle = ProcessingText;
        } else if (s.overtake_last_rtt_ms) {
            std::snprintf(detail, sizeof(detail), "%s · %lu ms", pc_label(s),
                          static_cast<unsigned long>(s.overtake_last_rtt_ms));
        } else {
            subtitle = pc_label(s);
        }
        break;
    }
    const char *active_note = active_overtake_note(s);
    if (*active_note && scene != ArcScene::Fault) subtitle = active_note;
    set_label(ui->overtake.title, title);
    label_color(ui->overtake.title, arc_gfx_accent(scene));
    set_label(ui->overtake.subtitle, subtitle);
}

void update_controls(const arc_telemetry_t &s)
{
    char buf[36];
    std::snprintf(buf, sizeof(buf), "%u%%", unsigned(ui->prefs.volume));
    set_label(ui->volume, buf);
    std::snprintf(buf, sizeof(buf), "%u%%", unsigned(ui->prefs.brightness));
    set_label(ui->brightness, buf);
    const uint16_t sec = ui->prefs.auto_sleep_sec;
    if (sec >= 120)
        std::snprintf(buf, sizeof(buf), "%um", unsigned(sec / 60));
    else if (sec)
        std::snprintf(buf, sizeof(buf), "%us", unsigned(sec));
    else
        std::snprintf(buf, sizeof(buf), "OFF");
    set_label(ui->auto_sleep->sub, buf);
    const bool pairing = s.ble_state == ARC_BLE_WAKING || s.ble_state == ARC_BLE_PAIRING;
    const char *pair = s.ble_state == ARC_BLE_CONNECTED ? "BT LINKED" : s.ble_bonds ? "BT RE-PAIR" : "BT PAIR";
    if (pairing) {
        std::snprintf(buf, sizeof(buf), "BT %s", ble_label(s.ble_state));
        pair = buf;
    }
    update_button(*ui->pair, pair, s.ble_state == ARC_BLE_CONNECTED ? Mint : Blue, !pairing);
    if (s.ble_bonds) {
        std::snprintf(buf, sizeof(buf), "%u BOND%s", unsigned(s.ble_bonds), s.ble_bonds == 1 ? "" : "S");
    } else {
        std::snprintf(buf, sizeof(buf), "NO BONDS");
    }
    set_label(ui->pair->sub, buf);
    update_button(*ui->sleep_now, "SLEEP NOW", Gold, can_sleep(s));
}

void update_details(const arc_telemetry_t &s)
{
    char buf[144];
    std::snprintf(buf, sizeof(buf), "%s · %s", s.node, arc_voice_is_live(&s) ? "VOICE LIVE" : "SYSTEM");
    set_label(ui->details_node, buf);
    set_label(ui->rows[0], s.wifi_ssid[0] ? s.wifi_ssid : "WiFi");
    if (s.wifi_state == ARC_WIFI_CONNECTED) {
        std::snprintf(buf, sizeof(buf), "%d dBm", int(s.wifi_rssi));
    } else {
        const char *state = s.wifi_state == ARC_WIFI_FAILED       ? "FAIL"
                            : s.wifi_state == ARC_WIFI_CONNECTING ? "SYNC"
                                                                  : "OFF";
        std::snprintf(buf, sizeof(buf), "%s · %lu", state, static_cast<unsigned long>(s.wifi_reconnects));
    }
    set_label(ui->wifi_reading, buf);
    const char *ip = s.wg_state == ARC_WG_UP ? s.wg_ip : s.wifi_ip;
    std::snprintf(buf, sizeof(buf), "%s · %s · %s", ip[0] ? ip : "·", wg_label(s.wg_state), time_source(s.time_source));
    set_label(ui->rows[1], buf);

    arc_usb_status_t usb;
    arc_usb_get_status(&usb);
    std::snprintf(buf, sizeof(buf), "%s · %s · %u bond%s",
                  usb.ready       ? "HOST"
                  : usb.suspended ? "SUSP"
                  : usb.mounted   ? "USB"
                                  : "NONE",
                  ble_label(s.ble_state), unsigned(s.ble_bonds), s.ble_bonds == 1 ? "" : "s");
    set_label(ui->rows[2], buf);
    std::snprintf(buf, sizeof(buf), "%s · try %u · %lu calls", overtake_label(s.overtake_state),
                  unsigned(s.overtake_attempt), static_cast<unsigned long>(s.overtake_calls));
    set_label(ui->rows[3], buf);

    const char *voice = !s.voice_configured                    ? "NO CONFIG"
                        : s.voice_state == ARC_VOICE_ERROR     ? "FAULT"
                        : !arc_voice_is_live(&s)               ? mic_status(s)
                        : s.voice_state == ARC_VOICE_LISTENING ? "LISTEN"
                        : s.voice_state == ARC_VOICE_SPEAKING  ? "SPEAKING"
                                                               : voice_label(s);
    std::snprintf(buf, sizeof(buf), "%s · TX%lu RX%lu · %s", voice, static_cast<unsigned long>(s.voice_tx_frames),
                  static_cast<unsigned long>(s.voice_rx_frames), mic_status(s));
    set_label(ui->rows[4], buf);
    if (s.battery_ready) {
        std::snprintf(buf, sizeof(buf), "%u%% · %umV %+dmA %.0fC", unsigned(s.battery_percent), unsigned(s.battery_mv),
                      int(s.battery_ma), double(s.battery_temp_c));
    } else {
        std::snprintf(buf, sizeof(buf), "%s", s.battery_present ? "INITIALIZING" : "USB POWER / NONE");
    }
    set_label(ui->rows[5], buf);
    const size_t dma_kb = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA) / 1024;
    std::snprintf(buf, sizeof(buf), "%zuK / %.1fM · %lus", dma_kb, s.free_psram_kb / 1024.0,
                  static_cast<unsigned long>(s.uptime_s));
    set_label(ui->rows[6], buf);
    const char *error = s.boot_error[0]                    ? s.boot_error
                        : s.overtake_last_error[0]         ? s.overtake_last_error
                        : s.voice_state == ARC_VOICE_ERROR ? s.voice_detail
                        : s.wifi_state == ARC_WIFI_FAILED  ? "Hotspot unreachable"
                        : s.wg_state == ARC_WG_FAILED      ? "Tunnel handshake failed"
                                                           : "";
    set_label(ui->rows[7], error[0] ? error : "NONE");
    label_color(ui->rows[7], error[0] ? 0xff9eae : White);
}

void persist_prefs()
{
    const arc_prefs_t &p = ui->prefs;
    arc_prefs_set(p.volume, p.brightness, p.auto_sleep_sec, true);
}

void set_drag(Drag drag)
{
    if (ui->drag == drag) return;
    if (ui->drag_changed) persist_prefs();
    ui->drag_changed = false;
    ui->drag = drag;
    lv_timer_set_period(ui->timer, drag == Drag::None ? CalmMs : FrameMs);
    lv_timer_ready(ui->timer);
}

bool adjust(Drag gauge, int value)
{
    const bool volume = gauge == Drag::Volume;
    const int lo = volume ? ARC_VOLUME_GAUGE.min : ARC_BRIGHTNESS_GAUGE.min;
    auto &pref = volume ? ui->prefs.volume : ui->prefs.brightness;
    value = std::clamp(value, lo, ARC_GAUGE_MAX);
    if (pref == value) return false;
    pref = static_cast<uint8_t>(value);
    if (volume) {
        (void)bsp_extra_codec_volume_set(value, nullptr);
        ui->volume_changed_at = esp_timer_get_time();
    } else {
        ui->dimmed = false;
        (void)bsp_display_brightness_set(value);
    }
    ui->refresh = true;
    return true;
}

void on_gauge(lv_event_t *event)
{
    const auto code = lv_event_get_code(event);
    if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        set_drag(Drag::None);
        return;
    }
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;
    lv_point_t point;
    lv_indev_get_point(indev, &point);
    const int x = point.x - Center, y = point.y - Center;
    const int radius2 = x * x + y * y;
    if (radius2 < GaugeInnerRadius * GaugeInnerRadius) return;
    constexpr float degrees_per_radian = 57.29577951308232f;
    float angle = atan2f(y, x) * degrees_per_radian;
    if (code == LV_EVENT_PRESSED) {
        // Endpoint buttons sit above the surface and own their press through release.
        if (radius2 > TextRadius * TextRadius) return;
        const bool volume = x < 0;
        const ArcGauge gauge = volume ? ARC_VOLUME_GAUGE : ARC_BRIGHTNESS_GAUGE;
        if (volume && angle < 0) angle += 360;
        if (angle < std::min(gauge.start, gauge.end) || angle > std::max(gauge.start, gauge.end)) return;
        set_drag(volume ? Drag::Volume : Drag::Brightness);
    }
    if (ui->drag == Drag::None) return;
    const ArcGauge gauge = ui->drag == Drag::Volume ? ARC_VOLUME_GAUGE : ARC_BRIGHTNESS_GAUGE;
    const float mid = (gauge.start + gauge.end) * .5f;
    angle += 360 * roundf((mid - angle) / 360);
    const float fraction = std::clamp((angle - gauge.start) / (gauge.end - gauge.start), 0.0f, 1.0f);
    const int value = static_cast<int>(lroundf(gauge.min + fraction * (ARC_GAUGE_MAX - gauge.min)));
    ui->drag_changed |= adjust(ui->drag, value);
}

void set_overlay(bool visible)
{
    ui->overlay_until = visible ? esp_timer_get_time() + OverlayUs : 0;
    lv_obj_set_hidden(ui->voice_overlay.obj, !(visible && ui->view == ArcView::Voice));
    lv_obj_set_hidden(ui->overtake_overlay.obj, !(visible && ui->view == ArcView::Overtake));
    lv_obj_set_hidden(ui->voice.obj, visible);
    lv_obj_set_hidden(ui->overtake.title.obj, visible);
    lv_obj_set_hidden(ui->overtake.subtitle.obj, visible);
    ui->refresh = true;
}

void set_view(ArcView view)
{
    if (view == ui->view) return;
    if (ui->drag != Drag::None) set_drag(Drag::None);
    ui->view = view;
    set_overlay(false);
    for (unsigned i = 0; i < std::size(ui->pages); ++i) {
        lv_obj_set_hidden(ui->pages[i], i != static_cast<unsigned>(view));
    }
    lv_timer_set_period(ui->timer, view == ArcView::Controls || view == ArcView::Details ? CalmMs : FrameMs);
    lv_timer_ready(ui->timer);
}

void open_details(ArcView back)
{
    ui->details_back = back;
    set_view(ArcView::Details);
}

void on_action(lv_event_t *event)
{
    const auto *button = static_cast<const Button *>(lv_event_get_user_data(event));
    lv_obj_t *target = lv_event_get_current_target_obj(event);
    if (!lv_obj_is_visible(target) || lv_obj_has_state(target, LV_STATE_DISABLED)) return;
    if (button && (!button->mark.enabled || button->view != ui->view)) return;
    const bool overlay_target =
        button ? button->overlay : target == ui->voice_overlay.obj || target == ui->overtake_overlay.obj;
    if (overlay_target && esp_timer_get_time() >= ui->overlay_until) return;
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;
    lv_point_t release;
    lv_indev_get_point(indev, &release);
    if (button) {
        lv_area_t bounds;
        lv_obj_get_coords(target, &bounds);
        if (!lv_area_is_point_on(&bounds, &release, 0)) return;
    }
    arc_state_snapshot(&ui->snap);
    const arc_telemetry_t &s = ui->snap;
    if (s.ota_active) return;
    switch (button ? button->action : Action::Surface) {
    case Action::Surface: {
        const int x = release.x - Center, y = release.y - Center;
        if (ui->view == ArcView::Hud) {
            if (x * x + (y + 10) * (y + 10) <= HomeTouchRadius * HomeTouchRadius) open_details(ArcView::Hud);
        } else if (x * x + y * y <= ARC_GFX_CLIP_RADIUS * ARC_GFX_CLIP_RADIUS) {
            set_overlay(!ui->overlay_until);
        }
        break;
    }
    case Action::Status:
        open_details(ArcView::Hud);
        break;
    case Action::Controls:
        set_view(ArcView::Controls);
        break;
    case Action::Details:
        open_details(ui->view);
        break;
    case Action::Back:
        set_view(ui->view == ArcView::Details && ui->details_back == ArcView::Controls ? ArcView::Controls
                                                                                       : main_view(s));
        break;
    case Action::Sleep:
        if (can_sleep(s)) {
            set_view(main_view(s));
            set_overlay(false);
            arc_power_request_standby();
        }
        break;
    case Action::HomePrimary:
        if (arc_overtake_is_active(&s))
            arc_action_request_overtake_abort();
        else if (arc_gfx_scene(ArcView::Hud, s, arc_now_ms()) == ArcScene::Fault) {
            arc_state_clear_voice_error();
            if (s.voice_state == ARC_VOICE_ERROR && (arc_voice_can_start(&s) || s.voice_paused)) {
                arc_action_request_voice_start();
            }
            if (s.wifi_state == ARC_WIFI_FAILED || s.wg_state == ARC_WG_FAILED) {
                arc_network_wake_wifi_retry();
            }
            if (s.overtake_state == ARC_OVERTAKE_ERROR) {
                arc_action_request_overtake_retry();
            }
        } else if (arc_voice_can_start(&s)) {
            arc_action_request_voice_start();
        }
        break;
    case Action::VoicePrimary:
        if (!s.voice_configured) break;
        if (ui->view == ArcView::Overtake) {
            if (arc_voice_is_live(&s)) arc_action_request_voice_mute_toggle();
        } else if (voice_needs_start(s) && arc_voice_can_start(&s)) {
            if (arc_voice_is_live(&s)) {
                arc_action_request_voice_start_listening();
            } else {
                arc_action_request_voice_start();
            }
        } else if (arc_voice_is_live(&s)) {
            arc_action_request_voice_mute_toggle();
        }
        set_overlay(true);
        break;
    case Action::End:
        if (arc_voice_is_live(&s)) arc_action_request_voice_stop();
        set_overlay(false);
        break;
    case Action::Abort:
        arc_action_request_overtake_abort();
        set_overlay(false);
        break;
    case Action::VolumeUp:
    case Action::VolumeDown:
        if (adjust(Drag::Volume, int(ui->prefs.volume) + (button->action == Action::VolumeUp ? PrefStep : -PrefStep))) {
            persist_prefs();
        }
        break;
    case Action::BrightnessUp:
    case Action::BrightnessDown:
        if (adjust(Drag::Brightness,
                   int(ui->prefs.brightness) + (button->action == Action::BrightnessUp ? PrefStep : -PrefStep))) {
            persist_prefs();
        }
        break;
    case Action::AutoSleep: {
        const auto *found =
            std::find(std::begin(AutoSleepOptions), std::end(AutoSleepOptions), ui->prefs.auto_sleep_sec);
        const auto next = found == std::end(AutoSleepOptions)
                              ? 0U
                              : static_cast<unsigned>(found - AutoSleepOptions + 1) % std::size(AutoSleepOptions);
        ui->prefs.auto_sleep_sec = AutoSleepOptions[next];
        persist_prefs();
        break;
    }
    case Action::Pair:
        arc_action_request_ble_pair();
        break;
    }
    ui->refresh = true;
    lv_timer_ready(ui->timer);
}

void render(const arc_telemetry_t &s, ArcScene scene, int64_t now, bool waking)
{
    if (!ui->image) return;
    ArcButtonMark marks[std::size(ui->buttons)];
    unsigned count = 0;
    const bool overlay = ui->overlay_until != 0;
    for (unsigned i = 0; i < ui->button_count; ++i) {
        const Button &b = ui->buttons[i];
        if (b.view == ui->view && b.overlay == overlay && !ui->ota && !lv_obj_is_hidden(b.obj) &&
            b.mark.shape != ArcMark::None) {
            marks[count++] = b.mark;
        }
    }
    const float overlay_fraction = overlay ? std::max(0.0f, float(ui->overlay_until - now) / OverlayUs) : 0;
    const float volume_ripple = ui->view == ArcView::Controls && ui->volume_changed_at
                                    ? std::max(0.0f, 1.0f - float(now - ui->volume_changed_at) / VolumeRippleUs)
                                    : 0;
    const ArcGfxFrame frame{ui->view, scene, ui->prefs, overlay_fraction, marks, count, volume_ripple, waking};
    ArcGfxDamage damage;
    if (arc_gfx_render(frame, s, &damage)) {
        lv_area_t coords;
        lv_obj_get_coords(ui->image, &coords);
        for (lv_area_t dirty : {damage.sculpture, damage.instruments, damage.static_layer}) {
            if (dirty.x1 > dirty.x2) continue;
            lv_area_move(&dirty, coords.x1, coords.y1);
            lv_obj_invalidate_area(ui->image, &dirty);
        }
    }
}

void restore_brightness()
{
    if (ui->dimmed) {
        ui->dimmed = false;
        (void)bsp_display_brightness_set(ui->prefs.brightness);
    }
}

void tick_ui(lv_timer_t *)
{
    const bool wake = arc_action_consume_screen_wake();
    if (arc_ui_is_sleeping() && !wake) return;
    arc_state_snapshot(&ui->snap);
    const arc_telemetry_t &s = ui->snap;
    lv_display_t *display = lv_display_get_default();
    const int64_t now = esp_timer_get_time();
    if (now >= ui->core_sample_after_us) lvgl_core.store(xPortGetCoreID(), std::memory_order_relaxed);
    const bool waking = wake && sleeping.exchange(false);
    if (waking || wake) {
        lv_display_trigger_activity(display);
        restore_brightness();
    }

    const ArcView primary = main_view(s);
    if (s.ota_active != ui->ota) {
        ui->ota = s.ota_active;
        lv_obj_set_hidden(ui->home_normal, ui->ota);
        lv_obj_set_hidden(ui->home_ota, !ui->ota);
        ui->refresh = true;
    }
    const bool auxiliary = ui->view == ArcView::Controls || ui->view == ArcView::Details;
    if (s.ota_active || !auxiliary || waking) set_view(primary);
    const bool toggle_page = arc_action_consume_ui_page_toggle();
    if (toggle_page && !s.ota_active) {
        if (ui->view == ArcView::Details)
            set_view(primary);
        else
            open_details(ui->view);
    }

    const uint32_t idle_ms = lv_display_get_inactive_time(display);
    const uint32_t sleep_ms = static_cast<uint32_t>(ui->prefs.auto_sleep_sec) * 1000;
    const bool auto_sleep = sleep_ms && can_sleep(s) && !arc_voice_is_live(&s) && !arc_power_auto_sleep_inhibited();
    if (auto_sleep && !waking) {
        if (idle_ms >= sleep_ms) {
            arc_power_request_standby();
            return;
        }
        const uint32_t dim_ms = sleep_ms > DimLeadMs ? sleep_ms - DimLeadMs : sleep_ms / 2;
        if (idle_ms >= dim_ms) {
            if (!ui->dimmed) {
                ui->dimmed = true;
                (void)bsp_display_brightness_set(std::min(ui->prefs.brightness, DimBrightness));
            }
        } else {
            restore_brightness();
        }
    } else {
        lv_display_trigger_activity(display);
        restore_brightness();
    }
    if (ui->overlay_until && now >= ui->overlay_until) set_overlay(false);
    const ArcScene scene = arc_gfx_scene(primary, s, now / 1000);
    const bool turn_changed = s.voice_turn != ui->voice_turn;
    ui->voice_turn = s.voice_turn;
    update_turn_indicator(s, now);
    if (ui->refresh || now >= ui->text_refresh_at || turn_changed ||
        scene != ui->scene || s.overtake_call_seq != ui->call_seq) {
        ui->refresh = false;
        ui->text_refresh_at = now + TextRefreshUs;
        ui->scene = scene;
        ui->call_seq = s.overtake_call_seq;
        switch (ui->view) {
        case ArcView::Hud:
            update_home(s, scene);
            break;
        case ArcView::Overtake:
            update_overtake(s, scene);
            break;
        case ArcView::Voice: {
            const bool quiet = s.voice_state != ARC_VOICE_LISTENING && s.voice_state != ARC_VOICE_SPEAKING &&
                               s.voice_state != ARC_VOICE_DESKTOP;
            const bool processing = scene == ArcScene::Thinking && s.voice_turn == ARC_VOICE_TURN_PROCESSING;
            set_label(ui->voice, processing ? ProcessingText : quiet || s.voice_muted ? voice_label(s) : "");
            label_color(ui->voice, arc_gfx_accent(scene));
            break;
        }
        case ArcView::Controls:
            update_controls(s);
            break;
        case ArcView::Details:
            update_details(s);
            break;
        }
        if (ui->overlay_until) update_overlay(s, scene);
    }
    render(s, scene, now, waking);
    if (waking) {
        (void)bsp_display_brightness_set(ui->prefs.brightness);
        (void)bsp_display_set_sleep(false);
    }
}

void tap_surface(lv_obj_t *obj)
{
    lv_obj_set_clickable(obj, true);
    lv_obj_add_event_cb(obj, on_action, LV_EVENT_SHORT_CLICKED, nullptr);
}

void build_overlay(Overlay &overlay, lv_obj_t *page, ArcView view)
{
    const bool overtake = view == ArcView::Overtake;
    overlay.obj = surface(page);
    tap_surface(overlay.obj);
    make_whisper(overlay.copy, overlay.obj, 168, 192);
    constexpr ArcMark mark = ArcMark::Overlay;
    overlay.vol = make_button(overlay.obj, view, Action::Controls, "VOL", 110, 99, 94, mark, Cyan, true, true);
    overlay.right =
        make_button(overlay.obj, view, overtake ? Action::Details : Action::Sleep, overtake ? "DETAILS" : SleepText,
                    250, 99, 94, mark, overtake ? Mint : Gold, true, true);
    overlay.primary = make_button(overlay.obj, view, Action::VoicePrimary, MuteText, overtake ? 94 : 110,
                                  overtake ? 252 : 260, overtake ? 84 : 90, mark, Cyan, true, true);
    overlay.end = make_button(overlay.obj, view, Action::End, EndText, overtake ? 266 : 250, overtake ? 252 : 260,
                              overtake ? 84 : 90, mark, Red, true, true);
    if (overtake) {
        overlay.abort =
            make_button(overlay.obj, view, Action::Abort, AbortText, Center, 281, 84, mark, Amber, true, true);
    }
    lv_obj_set_hidden(overlay.obj, true);
}

void build_home(lv_obj_t *page)
{
    ui->home_normal = surface(page);
    tap_surface(ui->home_normal);
    make_whisper(ui->home, ui->home_normal, 247, HomeSubtitleY);
    constexpr ArcView view = ArcView::Hud;
    ui->hud_status = make_button(ui->home_normal, view, Action::Status, "PWR · USB · WG · VCE", Center, 55, 164,
                                 ArcMark::None, Cyan);
    make_button(ui->home_normal, view, Action::Controls, "CTRL", 105, 279, 64, ArcMark::Dock, Cyan, true);
    ui->hud_primary =
        make_button(ui->home_normal, view, Action::HomePrimary, VoiceText, Center, 303, 82, ArcMark::Dock, Cyan, true);
    ui->hud_sleep =
        make_button(ui->home_normal, view, Action::Sleep, SleepText, 255, 279, 64, ArcMark::Dock, Gold, true);
    ui->home_ota = surface(page);
    centered(ui->ota_title, ui->home_ota, Center, 77, lv_font_montserrat_16, Cyan, 3);
    set_label(ui->ota_title, "UPDATING");
    centered(ui->ota_value, ui->home_ota, Center, 269, lv_font_montserrat_32, Cyan);
    centered(ui->ota_detail, ui->home_ota, Center, 293, lv_font_montserrat_12, Subtle);
    lv_obj_set_hidden(ui->home_ota, true);
}

void build_controls(lv_obj_t *page)
{
    constexpr ArcView view = ArcView::Controls;
    lv_obj_set_clickable(page, true);
    for (lv_event_code_t code : {LV_EVENT_PRESSED, LV_EVENT_PRESSING, LV_EVENT_RELEASED, LV_EVENT_PRESS_LOST}) {
        lv_obj_add_event_cb(page, on_gauge, code, nullptr);
    }
    centered(ui->volume, page, 77, 174, lv_font_montserrat_28, Cyan, 0, 90);
    centered(ui->brightness, page, 283, 174, lv_font_montserrat_28, Gold, 0, 90);
    make_button(page, view, Action::VolumeUp, "+", 95, 96, Touch, ArcMark::Endpoint, Cyan);
    make_button(page, view, Action::VolumeDown, "-", 95, 263, Touch, ArcMark::Endpoint, Cyan);
    make_button(page, view, Action::BrightnessUp, "+", 265, 96, Touch, ArcMark::Endpoint, Gold);
    make_button(page, view, Action::BrightnessDown, "-", 265, 263, Touch, ArcMark::Endpoint, Gold);
    ui->auto_sleep = make_button(page, view, Action::AutoSleep, "AUTO-SLEEP", Center, 105, 110, ArcMark::Bracket, Cyan,
                                 true, false, true);
    ui->pair =
        make_button(page, view, Action::Pair, "BT PAIR", Center, 174, 110, ArcMark::Bracket, Blue, true, false, true);
    ui->sleep_now = make_button(page, view, Action::Sleep, "SLEEP NOW", Center, 241, 110, ArcMark::Bracket, Gold, true);
    make_button(page, view, Action::Details, "INFO", 143, 301, 68, ArcMark::Arc, Cyan, true);
    make_button(page, view, Action::Back, BackText, 217, 301, 68, ArcMark::Arc, Cyan, true);
}

void build_details(lv_obj_t *page)
{
    constexpr const char *names[] = {"WiFi", "WG", "USB / BLE", "OVERTAKE", "VOICE", "BATTERY", "DMA / PSRAM", "ERROR"};
    static_assert(std::size(names) == ARC_GFX_TELEMETRY_ROWS);
    centered(ui->details_node, page, Center, 69, lv_font_montserrat_12, Steel);
    for (unsigned i = 0; i < std::size(names); ++i) {
        const int y = arc_gfx_telemetry_row_y(i);
        const int w = arc_gfx_chord_width(y, ARC_GFX_TELEMETRY_ROW_H, ARC_GFX_TELEMETRY_RADIUS);
        constexpr int key_x = 133, value_x = 158;
        const int left = Center - w / 2, right = Center + w / 2;
        make_label(ui->details_keys[i], page, left, y, key_x - left, lv_font_montserrat_12, Steel, LV_TEXT_ALIGN_RIGHT);
        set_label(ui->details_keys[i], names[i]);
        const int value_width = right - value_x;
        constexpr int wifi_reading_width = 56, column_gap = 4;
        const int main_width = i == 0 ? value_width - wifi_reading_width - column_gap : value_width;
        make_label(ui->rows[i], page, value_x, y, main_width, lv_font_montserrat_12, White, LV_TEXT_ALIGN_LEFT);
        if (i == 0) {
            make_label(ui->wifi_reading, page, right - wifi_reading_width, y, wifi_reading_width, lv_font_montserrat_12,
                       White, LV_TEXT_ALIGN_RIGHT);
        }
    }
    make_button(page, ArcView::Details, Action::Back, BackText, Center, 306, 74, ArcMark::Arc, Cyan, true);
}

void build_ui()
{
    lv_obj_t *screen = lv_screen_active();
    lv_obj_remove_style_all(screen);
    lv_obj_set_style_bg_color(screen, lv_color_hex(Black), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_set_scrollable(screen, false);
    if (arc_gfx_init(&ui->descriptor)) {
        ui->image = lv_image_create(screen);
        lv_image_set_src(ui->image, &ui->descriptor);
        lv_obj_set_clickable(ui->image, false);
    } else {
        ESP_LOGE(TAG, "Filament PSRAM allocation failed");
    }

    for (unsigned i = 0; i < std::size(ui->pages); ++i) {
        ui->pages[i] = surface(screen);
        lv_obj_set_hidden(ui->pages[i], i != static_cast<unsigned>(ArcView::Hud));
    }
    auto page = [](ArcView view) { return ui->pages[static_cast<unsigned>(view)]; };
    build_home(page(ArcView::Hud));
    lv_obj_t *voice = page(ArcView::Voice), *overtake = page(ArcView::Overtake);
    tap_surface(voice);
    tap_surface(overtake);
    centered(ui->voice, voice, Center, VoiceWhisperY, lv_font_montserrat_16, Cyan, 3);
    make_whisper(ui->overtake, overtake, OvertakeWhisperY, OvertakeSubtitleY);
    lv_obj_add_event_cb(ui->overtake.title.obj, on_overtake_title_drawn, LV_EVENT_DRAW_MAIN_END, nullptr);
    build_overlay(ui->voice_overlay, voice, ArcView::Voice);
    build_overlay(ui->overtake_overlay, overtake, ArcView::Overtake);
    build_controls(page(ArcView::Controls));
    build_details(page(ArcView::Details));
    centered(ui->controls_title, page(ArcView::Controls), Center, 51, lv_font_montserrat_16, Cyan, 1);
    set_label(ui->controls_title, "QUICK CONTROLS");
    constexpr int gauge_caption_offset = 93, gauge_caption_y = 150, gauge_caption_width = 82;
    centered(ui->speaker_label, page(ArcView::Controls), Center - gauge_caption_offset, gauge_caption_y,
             lv_font_montserrat_12, Cyan, 1, gauge_caption_width);
    set_label(ui->speaker_label, "SPEAKER");
    centered(ui->brightness_label, page(ArcView::Controls), Center + gauge_caption_offset, gauge_caption_y,
             lv_font_montserrat_12, Gold, 0, gauge_caption_width);
    set_label(ui->brightness_label, "BRIGHT");
    centered(ui->details_title, page(ArcView::Details), Center, 52, lv_font_montserrat_16, Cyan, 3);
    set_label(ui->details_title, "TELEMETRY");
    ui->turn_indicator = lv_obj_create(screen);
    lv_obj_remove_style_all(ui->turn_indicator);
    lv_obj_set_clickable(ui->turn_indicator, false);
    lv_obj_set_scrollable(ui->turn_indicator, false);
    lv_obj_set_size(ui->turn_indicator, TurnWidth, TurnHeight);
    lv_obj_set_pos(ui->turn_indicator, Center - TurnWidth / 2, TurnTop);
    lv_obj_set_hidden(ui->turn_indicator, true);
    lv_obj_add_event_cb(ui->turn_indicator, draw_turn_indicator, LV_EVENT_DRAW_MAIN, nullptr);
    ui->refresh = true;
    ui->timer = lv_timer_create(tick_ui, FrameMs, nullptr);
    ui->core_sample_after_us = esp_timer_get_time() + CoreWarmupUs;
    tick_ui(ui->timer);
}

uint32_t arc_lv_tick_ms() { return static_cast<uint32_t>(arc_now_ms()); }

} // namespace

extern "C" bool arc_ui_is_sleeping(void) { return sleeping.load(); }

extern "C" void arc_ui_get_display_stats(arc_ui_display_stats_t *out)
{
    *out = {lvgl_core.load(std::memory_order_relaxed), refresh_ms_x10.load(std::memory_order_relaxed),
            flush_wait_ms_x10.load(std::memory_order_relaxed)};
}

extern "C" void arc_ui_enter_standby(void)
{
    if (bsp_display_lock(1500)) {
        if (ui && ui->drag != Drag::None) set_drag(Drag::None);
        if (ui && ui->turn_indicator) lv_obj_set_hidden(ui->turn_indicator, true);
        if (!sleeping.exchange(true)) (void)bsp_display_set_sleep(true);
        bsp_display_unlock();
    }
    esp_err_t err = esp_lv_adapter_pause(1000);
    if (err != ESP_OK) ESP_LOGW(TAG, "esp_lv_adapter_pause failed: %s", esp_err_to_name(err));
}

extern "C" void arc_ui_exit_standby(void)
{
    // Let the LVGL task handle the panel refresh when it resumes.
    arc_action_request_screen_wake();
    const esp_err_t err = esp_lv_adapter_resume();
    if (err != ESP_OK) ESP_LOGW(TAG, "esp_lv_adapter_resume failed: %s", esp_err_to_name(err));
}

extern "C" esp_err_t arc_ui_init(void)
{
    void *storage = heap_caps_calloc(1, sizeof(Ui), ARC_PSRAM_CAPS);
    if (!storage) return ESP_ERR_NO_MEM;
    ui = new (storage) Ui{};
    arc_prefs_get(&ui->prefs);

    bsp_display_cfg_t cfg = {};
    cfg.lv_adapter_cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG();
    // Voice, WebSocket, and audio tasks remain above the renderer. The LVGL adapter
    // uses an external clock so its periodic tick can stay dormant in standby.
    cfg.lv_adapter_cfg.task_priority = 3;
    cfg.lv_adapter_cfg.tick_period_ms = 60000;
    cfg.lv_adapter_cfg.stack_in_psram = false;
    cfg.buffer_size = BSP_LCD_H_RES * CONFIG_BSP_LCD_BUFFER_HEIGHT;
    cfg.double_buffer = true;
    cfg.flags.buff_spiram = false;
    lv_display_t *display = bsp_display_start_with_config(&cfg);
    if (!display) {
        heap_caps_free(ui);
        ui = nullptr;
        return ESP_FAIL;
    }
    if (!bsp_display_lock(5000)) {
        heap_caps_free(ui);
        ui = nullptr;
        return ESP_ERR_TIMEOUT;
    }
    lv_tick_set_cb(arc_lv_tick_ms);
    for (const auto event : {LV_EVENT_REFR_START, LV_EVENT_REFR_READY, LV_EVENT_FLUSH_WAIT_START,
                             LV_EVENT_FLUSH_WAIT_FINISH}) {
        lv_display_add_event_cb(display, on_display_timing, event, nullptr);
    }
    build_ui();
    bsp_display_unlock();
    (void)bsp_display_brightness_set(ui->prefs.brightness);
    const esp_err_t err = bsp_display_show();
    if (err != ESP_OK) ESP_LOGW(TAG, "bsp_display_show returned %s", esp_err_to_name(err));
    return ESP_OK;
}

extern "C" esp_err_t arc_ui_start(void) { return arc_ui_init(); }
