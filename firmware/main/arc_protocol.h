#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "arc_state.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ARC_FW_VERSION "0.2.0"
#define ARC_NODE_LEN 16
#define ARC_NONCE_LEN 33
#define ARC_TOKEN_LEN 65
#define ARC_KEY_LEN 45
#define ARC_LABEL_MAX 128

#define ARC_USB_VID_TEXT "303A"
#define ARC_USB_PID_TEXT "4011"
#define ARC_CDC_BAUD 4000000

#define ARC_READY_PROBE "P\n"
#define ARC_READY_ACK 'R'
#define ARC_HEADER_ACK 'H'
#define ARC_CHUNK_ACK 'C'
#define ARC_VERIFIED_ACK 'V'
#define ARC_EXEC_ACK 'X'

/* Plain decimal literals (no C 'U' suffix) because ARC_STRINGIFY embeds these in PowerShell. */
#define ARC_HELPER_CHUNK_BYTES 1024
#define ARC_HELPER_ERROR_MAX 500
#define ARC_HELPER_HEADER_LIMIT 96U
#define ARC_HELPER_PREFIX_LIMIT 96U
#define ARC_HELPER_RESULT_LIMIT (8U * 1024U * 1024U)
#define ARC_CONTROL_LINE_LIMIT (64U * 1024U)

#define ARC_STRINGIFY_VALUE(value) #value
#define ARC_STRINGIFY(value) ARC_STRINGIFY_VALUE(value)

/* Hardened overtake procedure bootstrap: loops until Windows opens the COM port, answers P probes
 * with R so readiness does not depend on DTR, then executes the staged loader. */
#define ARC_BOOTSTRAP \
    "powershell -nop -c \"do{try{$p=[IO.Ports.SerialPort]::new((gcim " \
    "Win32_SerialPort|? PNPDeviceID -like '*VID_" ARC_USB_VID_TEXT \
    "&PID_" ARC_USB_PID_TEXT "*').DeviceID," ARC_STRINGIFY(ARC_CDC_BAUD) \
    ");$p.Open()}catch{sleep -m 500}}until($p.IsOpen);" \
    "while(($s=$p.ReadLine())-eq'P'){$p.Write('R')};iex $s\""

/* Hardened overtake procedure stage-2 loader: chunked 1 KiB transfer with R/H/C/V/X ACKs, SHA-256
 * verification, and structured ERR!<u16 len><utf8> failure reporting back to host. */
#define ARC_HELPER_STAGE \
    "$p.BaseStream.WriteByte(82);$p.BaseStream.Flush();try{" \
    "$h=$p.ReadLine();if($h -notmatch '^JRH1 (\\d+) ([0-9a-f]{64})$')" \
    "{throw 'Invalid Overtake header'};$n=[int]$Matches[1];$x=$Matches[2];" \
    "$p.BaseStream.WriteByte(72);$p.BaseStream.Flush();$b=[byte[]]::new($n);$o=0;" \
    "while($o -lt $n){$c=[Math]::Min(" ARC_STRINGIFY(ARC_HELPER_CHUNK_BYTES) ",$n-$o);$r=0;" \
    "while($r -lt $c){$r+=$p.Read($b,$o+$r,$c-$r)};$o+=$c;" \
    "$p.BaseStream.WriteByte(67);$p.BaseStream.Flush()};" \
    "$q=[BitConverter]::ToString([Security.Cryptography.SHA256]::Create().ComputeHash($b))" \
    ".Replace('-','').ToLowerInvariant();if($q -ne $x){throw 'Invalid Overtake payload'};" \
    "$p.BaseStream.WriteByte(86);$p.BaseStream.WriteByte(88);$p.BaseStream.Flush();" \
    "iex([Text.Encoding]::UTF8.GetString($b))}catch{" \
    "$e=[Text.Encoding]::UTF8.GetBytes($_.Exception.GetBaseException().Message);" \
    "$n=[Math]::Min($e.Length," ARC_STRINGIFY(ARC_HELPER_ERROR_MAX) ");$z=[BitConverter]::GetBytes([uint16]$n);" \
    "$p.BaseStream.Write([byte[]](69,82,82,33),0,4);" \
    "$p.BaseStream.Write($z,0,2);$p.BaseStream.Write($e,0,$n);" \
    "$p.BaseStream.Flush();$p.Close()}"

#ifdef __cplusplus
static_assert(sizeof(ARC_BOOTSTRAP) - 1 <= 255, "ARC_BOOTSTRAP exceeds Windows Run dialog limit");
#else
_Static_assert(sizeof(ARC_BOOTSTRAP) - 1 <= 255, "ARC_BOOTSTRAP exceeds Windows Run dialog limit");
#endif

bool arc_is_lower_hex(const char *value, size_t expected_len);
bool arc_is_base64_key(const char *value, bool optional);

void arc_encode_u32_le(uint8_t out[4], uint32_t value);
uint32_t arc_decode_u32_le(const uint8_t in[4]);
uint16_t arc_decode_u16_le(const uint8_t in[2]);
bool arc_is_error_magic(const uint8_t header[4]);

int arc_format_helper_prefix(char *out, size_t out_size, const char *nonce);
int arc_format_helper_header(char *out, size_t out_size, uint32_t payload_len, const char *sha256_hex);

void arc_sanitize_text(char *dst, size_t dst_size, const uint8_t *src, size_t src_len);
void arc_summarize_overtake_tool(const char *tool, const char *command_or_act,
                                 char *label_out, size_t label_size, char *arg_out, size_t arg_size,
                                 uint8_t *kind_out);

/* Decoded call arguments used for badge presentation. Missing coordinates are NAN. */
typedef struct {
    const char *command;
    const char *text;
    const char *name;
    const char *shortcut;
    const char *direction;
    double x;
    double y;
    double wheel_times;
    size_t batch_count;
    double screen_w;
    double screen_h;
} arc_overtake_arguments_t;

arc_overtake_tool_kind_t arc_describe_overtake_call(const char *tool,
                                                   const arc_overtake_arguments_t *arguments,
                                                   char *label, size_t label_size,
                                                   char *arg, size_t arg_size,
                                                   arc_overtake_motion_t *motion);

bool arc_validate_helper_hello_fields(
    const char *type,
    int version,
    const char *nonce,
    const char *expected_nonce,
    const char *label
);

#define ARC_VOICE_SAMPLE_RATE 16000U
#define ARC_VOICE_FRAME_SAMPLES 640U
#define ARC_VOICE_FRAME_BYTES (ARC_VOICE_FRAME_SAMPLES * 2U)
#define ARC_VOICE_WINDOW 16U

typedef struct {
    uint16_t rms;   /* 0..1000 perceptually scaled RMS */
    uint16_t bass;  /* 0..1000 low-frequency energy (< ~500 Hz) */
    uint16_t mid;   /* 0..1000 vocal formant energy (~500-2500 Hz) */
    uint16_t high;  /* 0..1000 crisp sibilance / consonant energy */
} arc_audio_bands_t;

void arc_analyze_pcm16_bands(const int16_t *samples, size_t count, arc_audio_bands_t *out);

bool arc_capture_window_stalled(uint32_t sent, uint32_t acked, uint32_t window,
                                int64_t full_since_ms, int64_t now_ms);
arc_voice_turn_t arc_voice_parse_turn(const char *turn);
const char *arc_voice_turn_name(arc_voice_turn_t turn);
bool arc_voice_status_is_activity(arc_voice_state_t previous_state, arc_voice_turn_t previous_turn,
                                  arc_voice_state_t state, arc_voice_turn_t turn);
bool arc_voice_turn_delays_standby(arc_voice_turn_t turn, int64_t started_ms, int64_t now_ms);
bool arc_voice_listening_idle(int64_t last_activity_ms, int64_t listening_since_ms, int64_t now_ms, bool saw_speaking);
bool arc_voice_bridge_rejected(const char *detail);
bool arc_voice_ws_rejected(int http_status, int close_code, const char *detail);
bool arc_voice_start_expired(int64_t deadline_ms, int64_t now_ms, bool has_audio_lease);
/* Zero means the WSS retry budget is exhausted. */
uint32_t arc_voice_retry_delay_ms(unsigned retries_started);

bool arc_stage_is_retryable(const char *stage);

#ifdef __cplusplus
}
#endif
