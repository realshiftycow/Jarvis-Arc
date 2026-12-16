#include "arc_protocol.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

bool arc_is_lower_hex(const char *value, size_t expected_len)
{
    if (!value || strlen(value) != expected_len) {
        return false;
    }
    for (size_t i = 0; i < expected_len; ++i) {
        unsigned char ch = (unsigned char)value[i];
        if (!isdigit(ch) && !(ch >= 'a' && ch <= 'f')) {
            return false;
        }
    }
    return true;
}

bool arc_is_base64_key(const char *value, bool optional)
{
    if (!value) {
        return optional;
    }
    size_t len = strlen(value);
    if (optional && len == 0) {
        return true;
    }
    if (len != 44 || value[43] != '=') {
        return false;
    }
    for (size_t i = 0; i < 43; ++i) {
        unsigned char ch = (unsigned char)value[i];
        if (!isalnum(ch) && ch != '+' && ch != '/') {
            return false;
        }
    }
    return true;
}

void arc_encode_u32_le(uint8_t out[4], uint32_t value)
{
    out[0] = (uint8_t)(value & 0xFFU);
    out[1] = (uint8_t)((value >> 8) & 0xFFU);
    out[2] = (uint8_t)((value >> 16) & 0xFFU);
    out[3] = (uint8_t)((value >> 24) & 0xFFU);
}

uint32_t arc_decode_u32_le(const uint8_t in[4])
{
    return (uint32_t)in[0] |
           ((uint32_t)in[1] << 8) |
           ((uint32_t)in[2] << 16) |
           ((uint32_t)in[3] << 24);
}

uint16_t arc_decode_u16_le(const uint8_t in[2])
{
    return (uint16_t)((uint16_t)in[0] | ((uint16_t)in[1] << 8));
}

bool arc_is_error_magic(const uint8_t header[4])
{
    return header[0] == 'E' && header[1] == 'R' && header[2] == 'R' && header[3] == '!';
}

int arc_format_helper_prefix(char *out, size_t out_size, const char *nonce)
{
    if (!out || out_size == 0 || !arc_is_lower_hex(nonce, ARC_NONCE_LEN - 1)) {
        return -1;
    }
    int written = snprintf(out, out_size, "$script:OvertakeNonce='%s';$script:OvertakeSerial=$p;", nonce);
    if (written <= 0 || (size_t)written >= out_size) {
        return -1;
    }
    return written;
}

int arc_format_helper_header(char *out, size_t out_size, uint32_t payload_len, const char *sha256_hex)
{
    if (!out || out_size == 0 || payload_len == 0 || !arc_is_lower_hex(sha256_hex, 64)) {
        return -1;
    }
    int written = snprintf(out, out_size, "JRH1 %lu %s\n", (unsigned long)payload_len, sha256_hex);
    if (written <= 0 || (size_t)written >= out_size) {
        return -1;
    }
    return written;
}

static const char *fold_codepoint(uint32_t ch)
{
    switch (ch) {
    case 0x2018: case 0x2019: return "'";
    case 0x201C: case 0x201D: return "\"";
    case 0x2013: case 0x2014: return "-";
    case 0x2026: return "...";
    case 0x00B7: return "\xC2\xB7";
    case 0x0104: return "A"; case 0x0105: return "a";
    case 0x0106: return "C"; case 0x0107: return "c";
    case 0x0118: return "E"; case 0x0119: return "e";
    case 0x0141: return "L"; case 0x0142: return "l";
    case 0x0143: return "N"; case 0x0144: return "n";
    case 0x015A: return "S"; case 0x015B: return "s";
    case 0x0179: case 0x017B: return "Z";
    case 0x017A: case 0x017C: return "z";
    case 0x0152: return "OE"; case 0x0153: return "oe";
    case 0x0178: return "Y";
    default: return NULL;
    }
}

void arc_sanitize_text(char *dst, size_t dst_size, const uint8_t *src, size_t src_len)
{
    if (!dst || dst_size == 0) return;
    static const char latin1[] =
        "AAAAAAACEEEEIIIIDNOOOOO OUUUUYTs"
        "aaaaaaaceeeeiiiidnooooo ouuuuyty";
    size_t out = 0;
    bool pending_space = false;
    for (size_t i = 0; src && i < src_len && out + 1 < dst_size;) {
        uint32_t ch = src[i++];
        if (ch >= 0x80) {
            unsigned tail = ch >= 0xC2 && ch <= 0xF4 ? (ch < 0xE0 ? 1 : ch < 0xF0 ? 2 : 3) : 0;
            if (tail) {
                ch &= 0x7F >> (tail + 1);
                unsigned consumed = 0;
                for (; consumed < tail && i < src_len && (src[i] & 0xC0) == 0x80; ++consumed) {
                    ch = (ch << 6) | (src[i++] & 0x3F);
                }
                const uint32_t minimum[] = {0, 0x80, 0x800, 0x10000};
                if (consumed != tail || ch < minimum[tail] || ch > 0x10FFFF ||
                    (ch >= 0xD800 && ch <= 0xDFFF)) ch = 0;
            } else {
                ch = 0;
            }
        }
        if (ch >= 0x0300 && ch <= 0x036F) continue; /* Decomposed accents. */
        const char *folded = fold_codepoint(ch);
        char ascii = ch > ' ' && ch < 0x7F ? (char)ch : ' ';
        if (ch >= 0xC0 && ch <= 0xFF) ascii = latin1[ch - 0xC0];
        if (!folded && ascii == ' ') {
            pending_space = out != 0;
            continue;
        }
        size_t width = folded ? strlen(folded) : 1;
        if (width + pending_space >= dst_size - out) break;
        if (pending_space) dst[out++] = ' ';
        if (folded) memcpy(dst + out, folded, width);
        else dst[out] = ascii;
        out += width;
        pending_space = false;
    }
    dst[out] = '\0';
}

static const char *skip_preference_assignments(const char *command)
{
    static const char *const names[] = {
        "$ErrorActionPreference", "$ProgressPreference", "$ConfirmPreference",
    };
    while (command) {
        while (isspace((unsigned char)*command)) ++command;
        const char *value = NULL;
        for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
            size_t len = strlen(names[i]);
            if (strncasecmp(command, names[i], len) != 0) continue;
            const char *equals = command + len;
            while (isspace((unsigned char)*equals)) ++equals;
            if (*equals == '=') value = equals + 1;
            break;
        }
        if (!value) break;
        char quote = 0;
        bool terminated = false;
        while (*value) {
            char ch = *value++;
            if (ch == '`' && quote != '\'' && *value) {
                if (*value == '\r' && value[1] == '\n') ++value;
                ++value;
            } else if (quote) {
                if (ch == quote) quote = 0;
            } else if (ch == '\'' || ch == '"') {
                quote = ch;
            } else if (ch == ';' || ch == '\n' || ch == '\r') {
                terminated = true;
                break;
            }
        }
        if (!terminated) break;
        command = value;
    }
    return command;
}

void arc_summarize_overtake_tool(const char *tool, const char *command_or_act,
                                 char *label_out, size_t label_size, char *arg_out, size_t arg_size,
                                 uint8_t *kind_out)
{
    char name[32];
    arc_sanitize_text(name, sizeof(name), (const uint8_t *)tool, tool ? strlen(tool) : 0);
    for (char *p = name; *p; ++p) {
        if (*p >= 'a' && *p <= 'z') {
            *p = (char)toupper((unsigned char)*p);
        }
    }

    static const struct {
        const char *name;
        arc_overtake_tool_kind_t kind;
        const char *label;
        const char *arg;
    } tools[] = {
        {"SCREENSHOT", ARC_TOOL_SCREENSHOT, NULL,     "Desktop capture"},
        {"POWERSHELL", ARC_TOOL_POWERSHELL, NULL,     NULL},
        {"APP",        ARC_TOOL_LAUNCH,     "LAUNCH", NULL},
        {"LAUNCH",     ARC_TOOL_LAUNCH,     NULL,     NULL},
        {"CLICK",      ARC_TOOL_CLICK,        NULL,     NULL},
        {"TYPE",       ARC_TOOL_TYPE,        NULL,     NULL},
        {"SHORTCUT",   ARC_TOOL_SHORTCUT,        NULL,     NULL},
        {"SCROLL",     ARC_TOOL_SCROLL,        NULL,     NULL},
        {"ACT",        ARC_TOOL_ACT,        NULL,     NULL},
        {"QUERY",      ARC_TOOL_QUERY,      NULL,     NULL},
    };
    const char *label = name[0] ? name : "TOOL";
    const char *arg = command_or_act;
    arc_overtake_tool_kind_t kind = ARC_TOOL_OTHER;
    for (size_t i = 0; i < sizeof(tools) / sizeof(tools[0]); ++i) {
        if (strcmp(name, tools[i].name) == 0) {
            kind = tools[i].kind;
            if (tools[i].label) label = tools[i].label;
            if (tools[i].arg) arg = tools[i].arg;
            break;
        }
    }
    if (kind == ARC_TOOL_POWERSHELL) arg = skip_preference_assignments(arg);
    arc_sanitize_text(label_out, label_size, (const uint8_t *)label, strlen(label));
    arc_sanitize_text(arg_out, arg_size, (const uint8_t *)arg, arg ? strlen(arg) : 0);
    if (kind_out) *kind_out = (uint8_t)kind;
}

static uint8_t format_shortcut(char *out, size_t size, const char *shortcut)
{
    uint8_t count = 0;
    size_t used = 0;
    if (!size) return 2;
    out[0] = '\0';
    while (shortcut && *shortcut) {
        const char *end = strchr(shortcut, '+');
        const char *next = end ? end + 1 : NULL;
        if (!end) end = shortcut + strlen(shortcut);
        char key[24];
        arc_sanitize_text(key, sizeof(key), (const uint8_t *)shortcut, end - shortcut);
        shortcut = next;
        if (!key[0]) continue;
        if (count < 3) ++count;
        for (char *p = key; *p; ++p) *p = (char)toupper((unsigned char)*p);
        int written = snprintf(out + used, size - used, "%s%s", used ? " + " : "", key);
        if (written < 0 || (size_t)written >= size - used) break;
        used += (size_t)written;
    }
    return count == 3 ? 3 : 2;
}

static void append_batch_count(char *arg, size_t arg_size, size_t batch_count)
{
    if (!arg || arg_size == 0 || batch_count <= 1) {
        return;
    }
    char suffix[40];
    int suffix_len = snprintf(suffix, sizeof(suffix), "%s%zu actions",
                              arg[0] ? " \xC2\xB7 " : "", batch_count);
    if (suffix_len <= 0 || (size_t)suffix_len >= sizeof(suffix)) {
        return;
    }
    size_t cur_len = strlen(arg);
    if (cur_len + (size_t)suffix_len < arg_size) {
        memcpy(arg + cur_len, suffix, (size_t)suffix_len + 1U);
    } else if (cur_len == 0) {
        snprintf(arg, arg_size, "%zu actions", batch_count);
    }
}

arc_overtake_tool_kind_t arc_describe_overtake_call(const char *tool,
                                                   const arc_overtake_arguments_t *arguments,
                                                   char *label, size_t label_size,
                                                   char *arg, size_t arg_size,
                                                   arc_overtake_motion_t *motion)
{
    *motion = (arc_overtake_motion_t) {
        .x = ARC_OVERTAKE_TARGET_CENTER, .y = ARC_OVERTAKE_TARGET_CENTER, .key_count = 2,
    };
    uint8_t kind;
    arc_summarize_overtake_tool(tool, arguments->command, label, label_size, arg, arg_size, &kind);
    const bool has_loc = isfinite(arguments->x) && isfinite(arguments->y);
    if (has_loc) {
        const double width = isfinite(arguments->screen_w) && arguments->screen_w > 0 ? arguments->screen_w : 1920.0;
        const double height = isfinite(arguments->screen_h) && arguments->screen_h > 0 ? arguments->screen_h : 1080.0;
        motion->x = (float)fmin(1, fmax(0, arguments->x / width));
        motion->y = (float)fmin(1, fmax(0, arguments->y / height));
    }

    switch (kind) {
    case ARC_TOOL_CLICK:
        if (has_loc) snprintf(arg, arg_size, "%.2f · %.2f", (double)motion->x, (double)motion->y);
        break;
    case ARC_TOOL_TYPE:
    case ARC_TOOL_LAUNCH: {
        const char *preview = kind == ARC_TOOL_TYPE
                                  ? (arguments->batch_count ? NULL : arguments->text)
                                  : arguments->name;
        if (preview) arc_sanitize_text(arg, arg_size, (const uint8_t *)preview, strlen(preview));
        break;
    }
    case ARC_TOOL_SHORTCUT:
        motion->key_count = format_shortcut(arg, arg_size, arguments->shortcut);
        break;
    case ARC_TOOL_SCROLL: {
        const char *direction = arguments->direction;
        double steps = arguments->wheel_times;
        if (steps != 0) {
            if (direction && strcasecmp(direction, "up") == 0) motion->scroll_dir = -1;
            else if (direction && strcasecmp(direction, "down") == 0) motion->scroll_dir = 1;
            else if (!direction && isfinite(steps)) motion->scroll_dir = steps > 0 ? 1 : -1;
        }
        if (direction && *direction) {
            if (isfinite(steps)) {
                char clean_direction[13];
                arc_sanitize_text(clean_direction, sizeof(clean_direction),
                                  (const uint8_t *)direction, strlen(direction));
                snprintf(arg, arg_size, "%s · %.0f", clean_direction, fabs(steps));
            } else {
                arc_sanitize_text(arg, arg_size, (const uint8_t *)direction, strlen(direction));
            }
        }
        break;
    }
    default:
        break;
    }
    append_batch_count(arg, arg_size, arguments->batch_count);
    return (arc_overtake_tool_kind_t)kind;
}

bool arc_validate_helper_hello_fields(
    const char *type,
    int version,
    const char *nonce,
    const char *expected_nonce,
    const char *label
)
{
    if (!type || strcmp(type, "helper") != 0 || version != 2) {
        return false;
    }
    if (!nonce || !expected_nonce || !arc_is_lower_hex(expected_nonce, ARC_NONCE_LEN - 1)) {
        return false;
    }
    if (strcmp(nonce, expected_nonce) != 0) {
        return false;
    }
    if (!label) {
        return false;
    }
    size_t label_len = strlen(label);
    return label_len >= 1 && label_len <= ARC_LABEL_MAX;
}

static uint16_t energy_to_norm(float rms)
{
    /* Perceptual log curve tuned for 16-bit speech (uses ESP32-S3 hardware single-precision FPU). */
    if (rms <= 80.0f) {
        return 0;
    }
    float db = 20.0f * log10f(rms / 32768.0f);
    /* Map -48 dBFS .. -6 dBFS -> 0 .. 1000 */
    float norm = (db + 48.0f) * (1000.0f / 42.0f);
    if (norm < 0.0f) {
        return 0;
    }
    if (norm > 1000.0f) {
        return 1000;
    }
    return (uint16_t)norm;
}

void arc_analyze_pcm16_bands(const int16_t *samples, size_t count, arc_audio_bands_t *out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (!samples || count == 0) {
        return;
    }
    /* Two lightweight 1-pole IIR splitters at 16 kHz:
     * lp_low ~ 450 Hz (alpha = 0.16), lp_mid ~ 2400 Hz (alpha = 0.52).
     * bass = lp_low, mid = lp_mid - lp_low, high = x - lp_mid. */
    float lp_low = 0.0f;
    float lp_mid = 0.0f;
    float sum_all = 0.0f;
    float sum_bass = 0.0f;
    float sum_mid = 0.0f;
    float sum_high = 0.0f;
    for (size_t i = 0; i < count; ++i) {
        float x = (float)samples[i];
        lp_low += 0.16f * (x - lp_low);
        lp_mid += 0.52f * (x - lp_mid);
        float bass = lp_low;
        float mid = lp_mid - lp_low;
        float high = x - lp_mid;
        sum_all += x * x;
        sum_bass += bass * bass;
        sum_mid += mid * mid;
        sum_high += high * high;
    }
    float inv = 1.0f / (float)count;
    out->rms = energy_to_norm(sqrtf(sum_all * inv));
    out->bass = energy_to_norm(sqrtf(sum_bass * inv) * 1.15f);
    out->mid = energy_to_norm(sqrtf(sum_mid * inv) * 1.45f);
    out->high = energy_to_norm(sqrtf(sum_high * inv) * 2.1f);
}

bool arc_capture_window_stalled(uint32_t sent, uint32_t acked, uint32_t window,
                                int64_t full_since_ms, int64_t now_ms)
{
    /* The gateway starts timing at the oldest unacked frame, before the window fills. */
    const int64_t stall_timeout_ms = 3800;
    return sent - acked >= window && full_since_ms != 0 && now_ms - full_since_ms >= stall_timeout_ms;
}

static const char *const voice_turn_names[] = {
    [ARC_VOICE_TURN_IDLE] = "idle",
    [ARC_VOICE_TURN_HEARING] = "hearing",
    [ARC_VOICE_TURN_PROCESSING] = "processing",
};

arc_voice_turn_t arc_voice_parse_turn(const char *turn)
{
    if (turn && strcmp(turn, voice_turn_names[ARC_VOICE_TURN_HEARING]) == 0) return ARC_VOICE_TURN_HEARING;
    if (turn && strcmp(turn, voice_turn_names[ARC_VOICE_TURN_PROCESSING]) == 0) return ARC_VOICE_TURN_PROCESSING;
    return ARC_VOICE_TURN_IDLE;
}

const char *arc_voice_turn_name(arc_voice_turn_t turn)
{
    if ((unsigned)turn >= sizeof(voice_turn_names) / sizeof(voice_turn_names[0])) {
        return voice_turn_names[ARC_VOICE_TURN_IDLE];
    }
    return voice_turn_names[turn];
}

bool arc_voice_status_is_activity(arc_voice_state_t previous_state, arc_voice_turn_t previous_turn,
                                  arc_voice_state_t state, arc_voice_turn_t turn)
{
    if (previous_turn != turn && (turn == ARC_VOICE_TURN_HEARING || turn == ARC_VOICE_TURN_PROCESSING)) {
        return true;
    }
    if (previous_state == state) {
        return false;
    }
    return state == ARC_VOICE_LISTENING || state == ARC_VOICE_SPEAKING || state == ARC_VOICE_DESKTOP ||
           state == ARC_VOICE_WAKING || state == ARC_VOICE_SWITCHING;
}

bool arc_voice_turn_delays_standby(arc_voice_turn_t turn, int64_t started_ms, int64_t now_ms)
{
    const int64_t turn_limit_ms = 35000;
    return turn != ARC_VOICE_TURN_IDLE && now_ms - started_ms < turn_limit_ms;
}

bool arc_voice_listening_idle(int64_t last_activity_ms, int64_t listening_since_ms, int64_t now_ms, bool saw_speaking)
{
    const int64_t idle_limit_ms = saw_speaking ? 15000 : 30000;
    return now_ms - last_activity_ms >= idle_limit_ms && now_ms - listening_since_ms >= idle_limit_ms;
}

bool arc_voice_bridge_rejected(const char *detail)
{
    static const char *const rejections[] = {
        "Phone pairing was rejected",
        "Superseded by new phone connection",
        "Authentication failed",
        "Unauthorized",
        "Forbidden",
        "Invalid token",
    };
    if (!detail) {
        return false;
    }
    for (size_t i = 0; i < sizeof(rejections) / sizeof(rejections[0]); ++i) {
        size_t len = strlen(rejections[i]);
        if (strncasecmp(detail, rejections[i], len) == 0 &&
            (detail[len] == '\0' || detail[len] == '.' || detail[len] == ':')) {
            return true;
        }
    }
    return false;
}

bool arc_voice_ws_rejected(int http_status, int close_code, const char *detail)
{
    bool http_rejected = http_status >= 400 && http_status < 500 &&
                         http_status != 408 && http_status != 425 && http_status != 429;
    return http_rejected || close_code == 1002 || close_code == 1003 || close_code == 1007 ||
           close_code == 1009 || close_code == 1010 || (close_code == 1008 && arc_voice_bridge_rejected(detail));
}

bool arc_voice_start_expired(int64_t deadline_ms, int64_t now_ms, bool has_audio_lease)
{
    return deadline_ms != 0 && now_ms >= deadline_ms && !has_audio_lease;
}

uint32_t arc_voice_retry_delay_ms(unsigned retries_started)
{
    /* Allow WireGuard time to re-handshake when the hotspot's uplink drops. */
    static const uint32_t delays_ms[] = {1000, 4000, 10000};
    return retries_started < sizeof(delays_ms) / sizeof(delays_ms[0]) ? delays_ms[retries_started] : 0;
}

bool arc_stage_is_retryable(const char *stage)
{
    if (!stage) {
        return false;
    }
    return strcmp(stage, "powershell_ready") == 0 ||
           strcmp(stage, "serial_read") == 0 ||
           strcmp(stage, "serial_write") == 0;
}
