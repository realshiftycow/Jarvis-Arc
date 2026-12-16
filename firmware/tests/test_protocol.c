#include "arc_protocol.h"
#include "arc_state.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static void test_bootstrap_and_stage(void)
{
    assert(strlen(ARC_BOOTSTRAP) <= 255);
    assert(strstr(ARC_BOOTSTRAP, "VID_303A&PID_4011") != NULL);
    assert(strstr(ARC_BOOTSTRAP, "-eq'P'") != NULL);
    assert(strstr(ARC_BOOTSTRAP, "$p.Write('R')") != NULL);
    assert(strstr(ARC_HELPER_STAGE, "69,82,82,33") != NULL);
    assert(strstr(ARC_HELPER_STAGE, "JRH1") != NULL);
    assert(strstr(ARC_HELPER_STAGE, "Min(1024,") != NULL);
    assert(strstr(ARC_HELPER_STAGE, ",500)") != NULL);
    assert(strstr(ARC_HELPER_STAGE, "1024U") == NULL);
    assert(strstr(ARC_HELPER_STAGE, "500U") == NULL);
}

static void test_validators(void)
{
    assert(arc_is_lower_hex("0123456789abcdef0123456789abcdef", 32));
    assert(!arc_is_lower_hex("0123456789ABCDEF0123456789abcdef", 32));
    assert(!arc_is_lower_hex("0123456789abcdef", 32));
    assert(!arc_is_lower_hex(NULL, 32));

    assert(arc_is_base64_key("AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=", false));
    assert(!arc_is_base64_key("AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", false));
    assert(!arc_is_base64_key("", false));
    assert(arc_is_base64_key("", true));
    assert(arc_is_base64_key(NULL, true));
}

static void test_endian_and_magic(void)
{
    uint8_t buf[4];
    arc_encode_u32_le(buf, 0x12345678U);
    assert(buf[0] == 0x78 && buf[1] == 0x56 && buf[2] == 0x34 && buf[3] == 0x12);
    assert(arc_decode_u32_le(buf) == 0x12345678U);

    uint8_t u16[2] = {0xF4, 0x01};
    assert(arc_decode_u16_le(u16) == 500U);

    uint8_t err_magic[4] = {'E', 'R', 'R', '!'};
    uint8_t not_magic[4] = {'J', 'R', 'S', '2'};
    assert(arc_is_error_magic(err_magic));
    assert(!arc_is_error_magic(not_magic));
}

static void test_formatters_and_sanitize(void)
{
    const char *nonce = "0123456789abcdef0123456789abcdef";
    const char *sha = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";

    char prefix[ARC_HELPER_PREFIX_LIMIT];
    int plen = arc_format_helper_prefix(prefix, sizeof(prefix), nonce);
    assert(plen > 0);
    assert(strcmp(prefix, "$script:OvertakeNonce='0123456789abcdef0123456789abcdef';$script:OvertakeSerial=$p;") == 0);
    assert(arc_format_helper_prefix(prefix, sizeof(prefix), "bad") < 0);

    char header[ARC_HELPER_HEADER_LIMIT];
    int hlen = arc_format_helper_header(header, sizeof(header), 12345U, sha);
    assert(hlen > 0);
    assert(strcmp(header, "JRH1 12345 0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\n") == 0);
    assert(arc_format_helper_header(header, sizeof(header), 0U, sha) < 0);

    char clean[32];
    const uint8_t dirty[] = "  \r\nAccess\t\tdenied\x07!\n  ";
    arc_sanitize_text(clean, sizeof(clean), dirty, sizeof(dirty) - 1);
    assert(strcmp(clean, "Access denied !") == 0);
}

static void test_unicode_fold(void)
{
    static const char input[] = "  ‘żółć’ — “gęślą jaźń” – … · ĄĆĘŁŃÓŚŹŻ  ";
    char clean[96];
    arc_sanitize_text(clean, sizeof(clean), (const uint8_t *)input, sizeof(input) - 1);
    assert(strcmp(clean, "'zolc' - \"gesla jazn\" - ... · ACELNOSZZ") == 0);

    static const char accents[] = "ÀéîñöÜ ß cafe\xCC\x81";
    arc_sanitize_text(clean, sizeof(clean), (const uint8_t *)accents, sizeof(accents) - 1);
    assert(strcmp(clean, "AeinoU s cafe") == 0);

    static const char invalid[] = "Bad\xED\xA0\x80" "payload\xE2\x82";
    arc_sanitize_text(clean, sizeof(clean), (const uint8_t *)invalid, sizeof(invalid) - 1);
    assert(strcmp(clean, "Bad payload") == 0);

    const uint8_t dot[] = "a·";
    arc_sanitize_text(clean, 3, dot, sizeof(dot) - 1);
    assert(strcmp(clean, "a") == 0);
    arc_sanitize_text(clean, 4, dot, sizeof(dot) - 1);
    assert(strcmp(clean, "a·") == 0);
    const uint8_t ellipsis[] = "a…";
    arc_sanitize_text(clean, 4, ellipsis, sizeof(ellipsis) - 1);
    assert(strcmp(clean, "a") == 0);
    arc_sanitize_text(clean, 5, ellipsis, sizeof(ellipsis) - 1);
    assert(strcmp(clean, "a...") == 0);
}

static void test_overtake_tool_summary(void)
{
    static const struct {
        const char *tool;
        const char *input;
        const char *label;
        const char *arg;
        arc_overtake_tool_kind_t kind;
    } cases[] = {
        {"screenshot", NULL, "SCREENSHOT", "Desktop capture", ARC_TOOL_SCREENSHOT},
        {"PowerShell", " \r\nGet-ItemProperty\t Internet  Settings ",
         "POWERSHELL", "Get-ItemProperty Internet Settings", ARC_TOOL_POWERSHELL},
        {"App", "notepad", "LAUNCH", "notepad", ARC_TOOL_LAUNCH},
        {"Click", "click(640,410)", "CLICK", "click(640,410)", ARC_TOOL_CLICK},
        {"Shortcut", "shortcut(enter)", "SHORTCUT", "shortcut(enter)", ARC_TOOL_SHORTCUT},
        {"PowerShell", " \t$ErrorActionPreference='Stop'; $ProgressPreference = 'SilentlyContinue';\n"
                       "$ConfirmPreference=\"High;Medium\";   Import-Csv rentals.csv",
         "POWERSHELL", "Import-Csv rentals.csv", ARC_TOOL_POWERSHELL},
        {"PowerShell", " $confirmPreference='High'; Write-Output ';'; $ProgressPreference='Continue';",
         "POWERSHELL", "Write-Output ';'; $ProgressPreference='Continue';", ARC_TOOL_POWERSHELL},
        {"PowerShell", "$ErrorActionPreference='Stop'\nGet-Date; Get-Location",
         "POWERSHELL", "Get-Date; Get-Location", ARC_TOOL_POWERSHELL},
        {"PowerShell", "$ProgressPreference='SilentlyContinue'\r\n$ConfirmPreference='High'\rGet-Date",
         "POWERSHELL", "Get-Date", ARC_TOOL_POWERSHELL},
        {"PowerShell", "$ConfirmPreference=\"High\nMedium\"; Get-Date",
         "POWERSHELL", "Get-Date", ARC_TOOL_POWERSHELL},
        {"PowerShell", "$ErrorActionPreference.ToString();", "POWERSHELL",
         "$ErrorActionPreference.ToString();", ARC_TOOL_POWERSHELL},
        {"PowerShell", "$ErrorActionPreference='Stop'", "POWERSHELL",
         "$ErrorActionPreference='Stop'", ARC_TOOL_POWERSHELL},
        {"custom\ttool", "\x1b" "note\x7f\x07\ttext", "CUSTOM TOOL", "note text", ARC_TOOL_OTHER},
        {NULL, NULL, "TOOL", "", ARC_TOOL_OTHER},
    };
    char label[20];
    char arg[64];
    uint8_t kind;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        arc_summarize_overtake_tool(cases[i].tool, cases[i].input, label, sizeof(label),
                                    arg, sizeof(arg), &kind);
        assert(kind == cases[i].kind);
        assert(strcmp(label, cases[i].label) == 0);
        assert(strcmp(arg, cases[i].arg) == 0);
    }

    char small[8];
    arc_summarize_overtake_tool("powershell", "  Get-ItemProperty", label, sizeof(label),
                                small, sizeof(small), &kind);
    assert(strcmp(small, "Get-Ite") == 0);
    arc_summarize_overtake_tool("Click", "click · type", label, sizeof(label), small, sizeof(small), &kind);
    assert(strcmp(small, "click") == 0);
}

static void test_overtake_action_args(void)
{
    char label[20], arg[64];
    arc_overtake_motion_t motion;
    static const struct {
        const char *tool;
        arc_overtake_arguments_t input;
        arc_overtake_tool_kind_t kind;
        const char *label, *arg;
        float x, y;
        int direction, keys;
    } cases[] = {
        {"Click", {.x = 1305.6, .y = 388.8}, ARC_TOOL_CLICK, "CLICK", "0.68 · 0.36", .68f, .36f, 0, 2},
        {"Click", {.x = 2200, .y = -9}, ARC_TOOL_CLICK, "CLICK", "1.00 · 0.00", 1, 0, 0, 2},
        {"Click", {.x = NAN, .y = 5}, ARC_TOOL_CLICK, "CLICK", "", .5f, .5f, 0, 2},
        {"Type", {.x = 960, .y = 270, .text = "  Zażółć …\n tekst "},
         ARC_TOOL_TYPE, "TYPE", "Zazolc ... tekst", .5f, .25f, 0, 2},
        {"Type", {.x = NAN, .y = NAN}, ARC_TOOL_TYPE, "TYPE", "", .5f, .5f, 0, 2},
        {"Shortcut", {.x = NAN, .y = NAN, .shortcut = "Ctrl+s"},
         ARC_TOOL_SHORTCUT, "SHORTCUT", "CTRL + S", .5f, .5f, 0, 2},
        {"Shortcut", {.x = NAN, .y = NAN, .shortcut = " Ctrl + shift + S "},
         ARC_TOOL_SHORTCUT, "SHORTCUT", "CTRL + SHIFT + S", .5f, .5f, 0, 3},
        {"Scroll", {.x = NAN, .y = NAN, .direction = "up", .wheel_times = 2},
         ARC_TOOL_SCROLL, "SCROLL", "up · 2", .5f, .5f, -1, 2},
        {"Scroll", {.x = 1920, .y = 1080, .direction = "DOWN", .wheel_times = NAN},
         ARC_TOOL_SCROLL, "SCROLL", "DOWN", 1, 1, 1, 2},
        {"Scroll", {.x = NAN, .y = NAN, .direction = "down"},
         ARC_TOOL_SCROLL, "SCROLL", "down · 0", .5f, .5f, 0, 2},
        {"Scroll", {.x = NAN, .y = NAN, .wheel_times = -3},
         ARC_TOOL_SCROLL, "SCROLL", "", .5f, .5f, -1, 2},
        {"Scroll", {.x = NAN, .y = NAN, .direction = "left", .wheel_times = 2},
         ARC_TOOL_SCROLL, "SCROLL", "left · 2", .5f, .5f, 0, 2},
        {"App", {.x = NAN, .y = NAN, .name = "  Notatnik Łódź "},
         ARC_TOOL_LAUNCH, "LAUNCH", "Notatnik Lodz", .5f, .5f, 0, 2},
        {"Click", {.x = 1305.6, .y = 388.8, .batch_count = 1},
         ARC_TOOL_CLICK, "CLICK", "0.68 · 0.36", .68f, .36f, 0, 2},
        {"Click", {.x = 1305.6, .y = 388.8, .batch_count = 4},
         ARC_TOOL_CLICK, "CLICK", "0.68 · 0.36 · 4 actions", .68f, .36f, 0, 2},
        {"Type", {.x = NAN, .y = NAN, .text = "top-secret-password", .batch_count = 1},
         ARC_TOOL_TYPE, "TYPE", "", .5f, .5f, 0, 2},
        {"Type", {.x = NAN, .y = NAN, .text = "top-secret-password", .batch_count = 3},
         ARC_TOOL_TYPE, "TYPE", "3 actions", .5f, .5f, 0, 2},
        {"Shortcut", {.x = NAN, .y = NAN, .shortcut = "Ctrl+s", .batch_count = 2},
         ARC_TOOL_SHORTCUT, "SHORTCUT", "CTRL + S · 2 actions", .5f, .5f, 0, 2},
        {"Scroll", {.x = NAN, .y = NAN, .direction = "down", .wheel_times = 3, .batch_count = 2},
         ARC_TOOL_SCROLL, "SCROLL", "down · 3 · 2 actions", .5f, .5f, 1, 2},
        {"Act", {.x = NAN, .y = NAN, .batch_count = 0},
         ARC_TOOL_ACT, "ACT", "", .5f, .5f, 0, 2},
        {"Act", {.x = NAN, .y = NAN, .batch_count = 3},
         ARC_TOOL_ACT, "ACT", "3 actions", .5f, .5f, 0, 2},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const arc_overtake_tool_kind_t kind =
            arc_describe_overtake_call(cases[i].tool, &cases[i].input, label, sizeof(label),
                                       arg, sizeof(arg), &motion);
        assert(kind == cases[i].kind);
        assert(strcmp(label, cases[i].label) == 0);
        assert(strcmp(arg, cases[i].arg) == 0);
        assert(fabsf(motion.x - cases[i].x) < .0001f);
        assert(fabsf(motion.y - cases[i].y) < .0001f);
        assert(motion.scroll_dir == cases[i].direction);
        assert(motion.key_count == cases[i].keys);
    }

    /* Small buffer preserves existing arg cleanly when batch suffix does not fit. */
    char tight[16];
    const arc_overtake_arguments_t click_batch = {.x = 1305.6, .y = 388.8, .batch_count = 4};
    assert(arc_describe_overtake_call("Click", &click_batch, label, sizeof(label),
                                      tight, sizeof(tight), &motion) == ARC_TOOL_CLICK);
    assert(strcmp(tight, "0.68 · 0.36") == 0);
    const arc_overtake_arguments_t empty_batch = {.x = NAN, .y = NAN, .batch_count = 12};
    assert(arc_describe_overtake_call("Type", &empty_batch, label, sizeof(label),
                                      tight, 6, &motion) == ARC_TOOL_TYPE);
    assert(strcmp(tight, "12 ac") == 0);
}

static void test_overtake_screen_dimensions(void)
{
    const double width = 1280;
    const double height = 720;
    const float center = ARC_OVERTAKE_TARGET_CENTER;
    const float default_ratio = 1.0f / 3.0f;
    const struct {
        double width, height;
        float x, y;
    } cases[] = {
        {width, height, center, center},
        {0, 0, default_ratio, default_ratio},
        {INFINITY, height, default_ratio, center},
        {width, -1, center, default_ratio},
    };
    char label[20], arg[64];
    arc_overtake_motion_t motion;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const arc_overtake_arguments_t input = {
            .x = width / 2, .y = height / 2,
            .screen_w = cases[i].width, .screen_h = cases[i].height,
        };
        assert(arc_describe_overtake_call("Click", &input, label, sizeof(label),
                                         arg, sizeof(arg), &motion) == ARC_TOOL_CLICK);
        assert(motion.x == cases[i].x && motion.y == cases[i].y);
    }
}

static void test_hello_and_retryable(void)
{
    const char *nonce = "0123456789abcdef0123456789abcdef";
    assert(arc_validate_helper_hello_fields("helper", 2, nonce, nonce, "DESKTOP-HOST"));
    assert(!arc_validate_helper_hello_fields("helper", 1, nonce, nonce, "DESKTOP-HOST"));
    assert(!arc_validate_helper_hello_fields("ready", 2, nonce, nonce, "DESKTOP-HOST"));
    assert(!arc_validate_helper_hello_fields("helper", 2, "ffffffffffffffffffffffffffffffff", nonce, "DESKTOP-HOST"));
    assert(!arc_validate_helper_hello_fields("helper", 2, nonce, nonce, ""));

    assert(arc_stage_is_retryable("powershell_ready"));
    assert(arc_stage_is_retryable("serial_read"));
    assert(arc_stage_is_retryable("serial_write"));
    assert(!arc_stage_is_retryable("usb_host"));
    assert(!arc_stage_is_retryable("helper_start"));
    assert(!arc_stage_is_retryable("helper_stage"));
    assert(!arc_stage_is_retryable("aborted"));
}

static void test_audio_band_analyzer(void)
{
    int16_t silence[ARC_VOICE_FRAME_SAMPLES] = {0};
    arc_audio_bands_t bands;
    arc_analyze_pcm16_bands(silence, ARC_VOICE_FRAME_SAMPLES, &bands);
    assert(bands.rms == 0 && bands.bass == 0 && bands.mid == 0 && bands.high == 0);

    int16_t low_tone[ARC_VOICE_FRAME_SAMPLES];
    int16_t high_tone[ARC_VOICE_FRAME_SAMPLES];
    for (size_t i = 0; i < ARC_VOICE_FRAME_SAMPLES; ++i) {
        double t = (double)i / (double)ARC_VOICE_SAMPLE_RATE;
        low_tone[i] = (int16_t)(12000.0 * sin(2.0 * 3.14159265 * 220.0 * t));
        high_tone[i] = (int16_t)(12000.0 * sin(2.0 * 3.14159265 * 4500.0 * t));
    }
    arc_audio_bands_t low_b, high_b;
    arc_analyze_pcm16_bands(low_tone, ARC_VOICE_FRAME_SAMPLES, &low_b);
    arc_analyze_pcm16_bands(high_tone, ARC_VOICE_FRAME_SAMPLES, &high_b);
    assert(low_b.rms > 500 && low_b.bass > low_b.high);
    assert(high_b.rms > 500 && high_b.high > high_b.bass);
}

static void test_voice_link_health(void)
{
    const uint32_t window = 4;
    const int64_t full_since_ms = 100;
    const int64_t stalled_at_ms = full_since_ms + 3800;
    assert(!arc_capture_window_stalled(window, 0, window, full_since_ms, stalled_at_ms - 1));
    assert(arc_capture_window_stalled(window, 0, window, full_since_ms, stalled_at_ms));
    assert(!arc_capture_window_stalled(window, 1, window, full_since_ms, stalled_at_ms));
    assert(!arc_capture_window_stalled(window, 0, window, 0, stalled_at_ms));

    const int policy_close = 1008;
    const char *pairing_rejected = "Phone pairing was rejected. Check pairing settings.";
    assert(arc_voice_bridge_rejected(pairing_rejected));
    assert(arc_voice_ws_rejected(0, policy_close, pairing_rejected));
    assert(arc_voice_ws_rejected(0, policy_close, "Superseded by new phone connection."));
    assert(arc_voice_ws_rejected(0, policy_close, "Authentication failed: wrong credentials"));
    assert(!arc_voice_ws_rejected(0, policy_close, NULL));
    assert(!arc_voice_ws_rejected(0, policy_close, ""));
    assert(!arc_voice_ws_rejected(0, policy_close, "Phone audio is overloaded."));
    assert(!arc_voice_ws_rejected(0, policy_close, "Phone audio configuration timed out."));
    assert(!arc_voice_ws_rejected(0, policy_close, "Phone connection setup timed out."));
    assert(arc_voice_ws_rejected(403, 0, NULL));
    assert(arc_voice_ws_rejected(0, 1002, NULL));
    assert(!arc_voice_ws_rejected(429, 0, NULL));
    assert(!arc_voice_ws_rejected(503, 0, NULL));
    assert(!arc_voice_ws_rejected(0, 1006, NULL));
}

static void test_voice_start_intent(void)
{
    const int64_t deadline_ms = 75000;
    assert(!arc_voice_start_expired(0, deadline_ms, false));
    assert(!arc_voice_start_expired(deadline_ms, deadline_ms - 1, false));
    assert(arc_voice_start_expired(deadline_ms, deadline_ms, false));
    assert(!arc_voice_start_expired(deadline_ms, deadline_ms, true));

    const uint32_t delays_ms[] = {1000, 4000, 10000};
    const unsigned max_retries = sizeof(delays_ms) / sizeof(delays_ms[0]);
    uint32_t total_delay_ms = 0;
    for (unsigned retry = 0; retry < max_retries; ++retry) {
        uint32_t delay_ms = arc_voice_retry_delay_ms(retry);
        assert(delay_ms == delays_ms[retry]);
        total_delay_ms += delay_ms;
    }
    assert(total_delay_ms == 15000);
    assert(arc_voice_retry_delay_ms(max_retries) == 0);
}

static void test_voice_turn_feedback(void)
{
    const arc_voice_turn_t idle = ARC_VOICE_TURN_IDLE;
    const arc_voice_turn_t hearing = ARC_VOICE_TURN_HEARING;
    const arc_voice_turn_t processing = ARC_VOICE_TURN_PROCESSING;
    const arc_voice_state_t listening = ARC_VOICE_LISTENING;
    assert(arc_voice_parse_turn(NULL) == idle);
    assert(arc_voice_parse_turn("future_turn") == idle);
    const arc_voice_turn_t turns[] = {idle, hearing, processing};
    const char *names[] = {"idle", "hearing", "processing"};
    for (size_t i = 0; i < sizeof(turns) / sizeof(turns[0]); ++i) {
        assert(arc_voice_parse_turn(names[i]) == turns[i]);
        assert(strcmp(arc_voice_turn_name(turns[i]), names[i]) == 0);
        assert(!arc_voice_status_is_activity(listening, turns[i], listening, turns[i]));
    }

    assert(arc_voice_status_is_activity(listening, idle, listening, hearing));
    assert(arc_voice_status_is_activity(listening, hearing, listening, processing));
    assert(!arc_voice_status_is_activity(listening, processing, listening, idle));

    const arc_voice_state_t active[] = {
        listening, ARC_VOICE_SPEAKING, ARC_VOICE_DESKTOP, ARC_VOICE_WAKING, ARC_VOICE_SWITCHING,
    };
    for (size_t i = 0; i < sizeof(active) / sizeof(active[0]); ++i) {
        assert(arc_voice_status_is_activity(ARC_VOICE_STARTING, idle, active[i], idle));
        assert(!arc_voice_status_is_activity(active[i], idle, active[i], idle));
    }
    assert(!arc_voice_status_is_activity(listening, hearing, ARC_VOICE_SLEEPING, idle));
}

static void test_battery_standby_during_turn(void)
{
    const int64_t started_ms = 1000;
    const int64_t hold_end_ms = started_ms + 35000;
    const int64_t post_reply_idle_ms = 15000;
    const int64_t no_speech_idle_ms = 30000;
    const int64_t last_held_ms = hold_end_ms - 1;
    int64_t activity_ms = started_ms;

    assert(!arc_voice_turn_delays_standby(ARC_VOICE_TURN_IDLE, started_ms, started_ms));
    assert(arc_voice_turn_delays_standby(ARC_VOICE_TURN_HEARING, started_ms, started_ms));
    for (int64_t now = started_ms; now <= hold_end_ms; ++now) {
        if (arc_voice_turn_delays_standby(ARC_VOICE_TURN_PROCESSING, started_ms, now)) {
            activity_ms = now;
        }
        assert(!arc_voice_listening_idle(activity_ms, started_ms, now, true));
    }

    assert(activity_ms == last_held_ms);
    assert(!arc_voice_listening_idle(activity_ms, started_ms, activity_ms + post_reply_idle_ms - 1, true));
    assert(arc_voice_listening_idle(activity_ms, started_ms, activity_ms + post_reply_idle_ms, true));
    assert(!arc_voice_listening_idle(activity_ms, started_ms, activity_ms + no_speech_idle_ms - 1, false));
    assert(arc_voice_listening_idle(activity_ms, started_ms, activity_ms + no_speech_idle_ms, false));
}

int main(void)
{
    test_bootstrap_and_stage();
    test_validators();
    test_endian_and_magic();
    test_formatters_and_sanitize();
    test_unicode_fold();
    test_overtake_tool_summary();
    test_overtake_action_args();
    test_overtake_screen_dimensions();
    test_hello_and_retryable();
    test_audio_band_analyzer();
    test_voice_link_health();
    test_voice_start_intent();
    test_voice_turn_feedback();
    test_battery_standby_during_turn();
    printf("All arc_protocol tests passed.\n");
    return 0;
}
