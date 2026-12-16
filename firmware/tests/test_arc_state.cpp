#include "arc.h"
#include "arc_gfx.h"

#include <cassert>
#include <string.h>

#include "boot_button_sources.inc"

namespace {

constexpr auto Idle = ARC_VOICE_TURN_IDLE;
constexpr auto Hearing = ARC_VOICE_TURN_HEARING;
constexpr auto Processing = ARC_VOICE_TURN_PROCESSING;
constexpr auto Listening = ARC_VOICE_LISTENING;
constexpr auto Speaking = ARC_VOICE_SPEAKING;
constexpr auto Desktop = ARC_VOICE_DESKTOP;
constexpr int64_t CompleteWindowMs = 5000;
constexpr int64_t ScreenshotHoldMs = 1450;
constexpr int64_t SummaryDelayMs = 900;
constexpr char CompletionNote[] = "Desktop task finished";
constexpr arc_overtake_motion_t ActivityMotion{.25f, .75f, -1, 3};
int64_t now_ms = 1000;
bool standby_requested;
bool wake_requested;

arc_telemetry_t snapshot()
{
    arc_telemetry_t s;
    arc_state_snapshot(&s);
    return s;
}

ArcScene overtake_scene()
{
    return arc_gfx_scene(ArcView::Overtake, snapshot(), now_ms);
}

void progress(arc_overtake_agent_status_t status)
{
    arc_state_set_overtake_progress(status, 1, 4, nullptr, CompletionNote);
}

void new_completion()
{
    progress(ARC_AGENT_THINKING);
    progress(ARC_AGENT_COMPLETED);
}

void test_turn_allowlist()
{
    const arc_voice_state_t accepted[] = {Listening, ARC_VOICE_WAKING, Desktop};
    const arc_voice_state_t rejected[] = {
        ARC_VOICE_OFF, ARC_VOICE_CONNECTING, ARC_VOICE_READY, ARC_VOICE_IDLE, ARC_VOICE_STARTING,
        Speaking, ARC_VOICE_SLEEPING, ARC_VOICE_RECONNECTING, ARC_VOICE_SWITCHING, ARC_VOICE_ERROR,
    };
    const arc_voice_turn_t turns[] = {Hearing, Processing};
    for (const auto turn : turns) {
        for (const auto state : accepted) {
            assert(arc_state_set_voice_status(state, turn, true, false, nullptr, nullptr) == turn);
            const auto s = snapshot();
            assert(s.voice_state == state && s.voice_turn == turn);
        }
        for (const auto state : rejected) {
            assert(arc_state_set_voice_status(state, turn, true, false, nullptr, nullptr) == Idle);
            const auto s = snapshot();
            assert(s.voice_state == state && s.voice_turn == Idle);
        }
    }
}

void test_overtake_activity_scenes()
{
    constexpr char Label[] = "Activity";
    constexpr char Arg[] = "HUD detail";
    constexpr uint32_t ResultBytes = 2048;
    constexpr uint32_t RttMs = 120;
    constexpr struct {
        arc_overtake_tool_kind_t kind;
        ArcScene scene;
        bool ok;
    } cases[] = {
        {ARC_TOOL_SCREENSHOT, ArcScene::Screenshot, true},
        {ARC_TOOL_CLICK, ArcScene::Click, true},
        {ARC_TOOL_TYPE, ArcScene::Type, true},
        {ARC_TOOL_SHORTCUT, ArcScene::Shortcut, true},
        {ARC_TOOL_SCROLL, ArcScene::Scroll, false},
    };
    const arc_voice_state_t modes[] = {Listening, Desktop};
    arc_state_set_overtake(ARC_OVERTAKE_PAIRED, nullptr, nullptr, nullptr, 0);
    for (const auto mode : modes) {
        arc_state_set_voice(mode, true, false, nullptr, nullptr);
        const auto idle_scene = mode == Desktop ? ArcScene::Desktop : ArcScene::Paired;
        assert(overtake_scene() == idle_scene);
        for (const auto &test : cases) {
            const auto before = snapshot();
            arc_state_overtake_call_pulse(test.kind, Label, Arg, ActivityMotion, test.ok, ResultBytes, RttMs);
            const auto s = snapshot();
            assert(!s.overtake_call_in_flight && s.overtake_call_finished_ms == now_ms);
            assert(s.overtake_call_seq == before.overtake_call_seq + 1);
            assert(s.overtake_calls == before.overtake_calls + test.ok);
            assert(s.overtake_last_ok == test.ok && s.overtake_last_rx_bytes == ResultBytes &&
                   s.overtake_last_rtt_ms == RttMs);
            assert(s.overtake_target_x == ActivityMotion.x && s.overtake_target_y == ActivityMotion.y);
            assert(s.overtake_scroll_dir == ActivityMotion.scroll_dir && s.overtake_key_count == ActivityMotion.key_count);
            assert(strcmp(s.overtake_tool_label, Label) == 0 && strcmp(s.overtake_tool_arg, Arg) == 0);
            assert(overtake_scene() == test.scene);
            now_ms += ScreenshotHoldMs;
            assert(overtake_scene() == idle_scene);
        }
    }
}

void test_overtake_activity_preserves_in_flight_call()
{
    arc_state_overtake_call_begin(ARC_TOOL_POWERSHELL, "PowerShell", "Get-Date", ActivityMotion);
    const auto active = snapshot();
    arc_state_overtake_call_pulse(ARC_TOOL_CLICK, "Click", nullptr, {}, true, 0, 0);
    const auto s = snapshot();
    assert(s.overtake_call_in_flight && s.overtake_call_seq == active.overtake_call_seq);
    assert(s.overtake_call_finished_ms == active.overtake_call_finished_ms && s.overtake_calls == active.overtake_calls);
    assert(strcmp(s.overtake_tool_label, active.overtake_tool_label) == 0 &&
           strcmp(s.overtake_tool_arg, active.overtake_tool_arg) == 0);
    assert(overtake_scene() == ArcScene::PowerShell);
    arc_state_overtake_call_end(true, 0, 0);
    now_ms += ScreenshotHoldMs;
    assert(overtake_scene() == ArcScene::Desktop);
}

void test_unseen_completion_survives_summary()
{
    constexpr arc_overtake_motion_t motion{ARC_OVERTAKE_TARGET_CENTER, ARC_OVERTAKE_TARGET_CENTER, 0, 0};
    arc_state_set_overtake(ARC_OVERTAKE_PAIRED, nullptr, nullptr, nullptr, 0);
    arc_state_set_voice(Listening, true, false, nullptr, nullptr);
    arc_state_overtake_call_begin(ARC_TOOL_SCREENSHOT, "Screenshot", nullptr, motion);
    arc_state_overtake_call_end(true, 4096, 100);
    new_completion();
    const auto completion = snapshot();
    assert(overtake_scene() == ArcScene::Screenshot);

    now_ms += SummaryDelayMs;
    arc_state_set_voice(Speaking, true, false, nullptr, nullptr);
    assert(overtake_scene() == ArcScene::Screenshot);
    now_ms += ScreenshotHoldMs - SummaryDelayMs;
    assert(overtake_scene() == ArcScene::Speaking);
    progress(ARC_AGENT_COMPLETED);
    arc_state_set_voice(Listening, true, false, nullptr, nullptr);
    assert(overtake_scene() == ArcScene::Complete);
    assert(snapshot().overtake_completed_at_ms == completion.overtake_completed_at_ms);

    arc_state_mark_overtake_completion_shown(completion.overtake_completion_seq);
    arc_state_set_voice(Speaking, true, false, nullptr, nullptr);
    arc_state_set_voice(Listening, true, false, nullptr, nullptr);
    progress(ARC_AGENT_COMPLETED);
    assert(overtake_scene() == ArcScene::Paired);
    assert(snapshot().overtake_agent_status == ARC_AGENT_COMPLETED);
    assert(snapshot().overtake_completion_seq == completion.overtake_completion_seq);
}

void test_unseen_completion_expires_or_yields_to_a_user_turn()
{
    arc_state_set_voice(Speaking, true, false, nullptr, nullptr);
    new_completion();
    const auto completion = snapshot();
    assert(completion.overtake_completion_pending && overtake_scene() == ArcScene::Speaking);
    now_ms += CompleteWindowMs;
    arc_state_set_voice(Listening, true, false, nullptr, nullptr);
    progress(ARC_AGENT_COMPLETED);
    assert(overtake_scene() == ArcScene::Paired);
    assert(snapshot().overtake_completed_at_ms == completion.overtake_completed_at_ms);
    assert(snapshot().overtake_completion_seq == completion.overtake_completion_seq);

    const arc_voice_turn_t turns[] = {Hearing, Processing};
    for (const auto turn : turns) {
        new_completion();
        assert(overtake_scene() == ArcScene::Complete);
        arc_state_set_voice_status(Listening, turn, true, false, nullptr, nullptr);
        arc_state_set_voice(Listening, true, false, nullptr, nullptr);
        progress(ARC_AGENT_COMPLETED);
        assert(overtake_scene() == ArcScene::Paired);
    }
}

void test_boot_short_press()
{
    const auto direct = parse_assistant_state("overtake_direct_control");
    const auto desktop = parse_assistant_state("desktop_control");
    assert(direct == Desktop && desktop == Desktop);

    const struct {
        arc_voice_state_t voice;
        arc_overtake_state_t overtake;
        uint16_t speaker_rms;
        bool interrupt;
    } cases[] = {
        {direct, ARC_OVERTAKE_PAIRED, 0, true},
        {desktop, ARC_OVERTAKE_IDLE, 0, false},
        {Listening, ARC_OVERTAKE_PAIRED, 0, false},
        {Listening, ARC_OVERTAKE_IDLE, 0, false},
        {Speaking, ARC_OVERTAKE_IDLE, 0, true},
        {Listening, ARC_OVERTAKE_IDLE, 1, true},
    };
    for (const auto &test : cases) {
        arc_state_set_overtake(test.overtake, nullptr, nullptr, nullptr, 0);
        arc_state_set_voice(test.voice, true, false, nullptr, nullptr);
        arc_state_set_spk_levels(test.speaker_rms, 0, 0, 0);
        boot_button_short_cb(nullptr, nullptr);
        assert(arc_action_consume_screen_wake());
        assert(arc_action_consume_voice_interrupt() == test.interrupt);
        assert(arc_action_consume_voice_mute_toggle() == !test.interrupt);
        assert(!arc_action_consume_overtake_abort());
    }
    arc_state_set_spk_levels(0, 0, 0, 0);
}

void test_boot_long_press()
{
    const struct {
        arc_overtake_state_t overtake;
        bool standby;
        bool abort;
    } cases[] = {
        {ARC_OVERTAKE_WAITING, false, true},
        {ARC_OVERTAKE_LAUNCHING, false, true},
        {ARC_OVERTAKE_PAIRED, false, true},
        {ARC_OVERTAKE_WAITING, true, true},
        {ARC_OVERTAKE_IDLE, false, false},
        {ARC_OVERTAKE_IDLE, true, false},
    };
    for (const auto &test : cases) {
        arc_state_set_standby(test.standby);
        arc_state_set_overtake(test.overtake, nullptr, nullptr, nullptr, 0);
        arc_state_set_voice(Desktop, !test.standby, false, nullptr, nullptr);
        standby_requested = false;
        wake_requested = false;
        boot_button_long_cb(nullptr, nullptr);
        assert(arc_action_consume_overtake_abort() == test.abort);
        assert(arc_action_consume_screen_wake() == test.abort);
        assert(standby_requested == (!test.abort && !test.standby));
        assert(wake_requested == test.standby);
    }
}

} // namespace

extern "C" int64_t esp_timer_get_time() { return now_ms * 1000; }
extern "C" void arc_overtake_notify() {}
extern "C" void arc_voice_notify() {}
extern "C" void arc_power_request_standby() { standby_requested = true; }
extern "C" void arc_power_request_wake(bool start_voice)
{
    assert(!start_voice);
    wake_requested = true;
}

int main()
{
    arc_state_init();
    arc_state_set_identity("test", true, nullptr);
    test_turn_allowlist();
    test_overtake_activity_scenes();
    test_overtake_activity_preserves_in_flight_call();
    test_unseen_completion_survives_summary();
    test_unseen_completion_expires_or_yields_to_a_user_turn();
    test_boot_short_press();
    test_boot_long_press();
}
