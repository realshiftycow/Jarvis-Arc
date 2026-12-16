# Skydive 1-to-1 Linux Harness Specification

Complete protocol, media, timing, and input specification for replicating the OpenAI Skydive (`26.1213.1002518`) desktop agent harness 1-to-1 on Linux.

## 1. Network Requirement

**Outside the US, route all OpenAI signaling and WebRTC traffic through a US exit proxy.**

- Example proxy setup (US VPS running `sing-box` with a mixed HTTP + SOCKS5 inbound over WireGuard, e.g. `<proxy_host>:1080`):
  - HTTP/HTTPS signaling & REST: `http://<proxy_host>:1080`
  - WebRTC UDP media & data channel: `socks5h://<proxy_host>:1080` (SOCKS5 `UDP ASSOCIATE`)
- **Critical MTU constraint:** Over WireGuard (`MTU 1280`), cap outbound RTP payloads to `<= 1050` bytes (`RTP 12B + SRTP 16B + SOCKS5 UDP header 10B + IP/UDP 28B` fits under `1280B` without fragmentation or drops).
- **UDP packet-rate constraint (LAN -> WireGuard path):** Some router hardware NAT offload implementations (e.g. `hwnat`) drop sustained LAN->WireGuard UDP flows exceeding ~30 pps after ~0.7-1.0 s (affecting 50 pps Opus audio, 10 Hz DataChannel bursts, and video above ~30 pkt/s). High-rate WebRTC over WireGuard requires either hardware NAT offload disabled or carrying WebRTC datagrams over a TCP tunnel to the exit proxy and converting back to UDP there.
- Never allow direct ICE host/srflx candidates or direct HTTP traffic to OpenAI endpoints from local non-US interfaces. Route WebRTC either via a SOCKS5 UDP socket wrapper (as in `scripts/probe_webrtc.py`) or a local TUN client (`sing-box` / `tun2socks`) targeting your US exit node.

## 2. Authentication & HTTP Signaling

### Auth & Auxiliary REST Endpoints

| Endpoint | Method | Purpose |
| --- | --- | --- |
| `https://chatgpt.com/realtime/sd` | `POST` | WebRTC SDP offer/answer exchange + session bootstrap |
| `https://chatgpt.com/backend-api/tbo/primary` | `GET` | Fetch user's primary Dot (`selection.aeon_id` -> `session.dot_id`) |
| `https://chatgpt.com/backend-api/wham/usage` | `GET` | Usage / rate-limit window status |

Required HTTP headers:

```http
Authorization: Bearer <chatgpt_oauth_access_token>
ChatGPT-Account-ID: <account_uuid>
OAI-Client-Version: 26.1213.1002518
User-Agent: Skydive/1.0 (macOS) SkydiveEvents/1
Content-Type: application/json
```

For `/backend-api/tbo/primary`, also include `X-OpenAI-Product-Sku: aeon` and `Accept: application/json`.

### `POST /realtime/sd` Request & Response

Request body (client-enforced max: `10 MiB` total offer, `8 MiB` bootstrap session):

```json
{
  "session": { ... },
  "transport": {
    "type": "webrtc",
    "dcid": 0,
    "sdp": "<local WebRTC SDP offer>"
  }
}
```

- Returns `HTTP/2 201` with:
  ```json
  {
    "session": { "id": "rtc_<session_id>" },
    "transport": { "type": "webrtc", "sdp": "<remote SDP answer>" }
  }
  ```
- HTTP `201` only validates auth and `transport`. `session` validation happens asynchronously after the SCTP data channel opens: valid sessions receive `session.created`; invalid sessions receive `error` (`invalid_session` / `client_upgrade_required`) followed by SCTP abort.

## 3. WebRTC Transport Configuration

- **Media transceivers (exact SDP order):**
  1. `m=audio` (`sendrecv`): Opus `48000/2` (`minptime=10;useinbandfec=1`)
  2. `m=video` (`sendonly`): H.264 `90000` (`profile-level-id=42e01f;packetization-mode=1;level-asymmetry-allowed=1`)
  3. `m=application` (`UDP/DTLS/SCTP webrtc-datachannel`): SCTP port `5000`
- **Pre-negotiated DataChannel (mandatory):**
  - Must be created as `negotiated = true`, `id = 0`, `label = ""`, `ordered = true`.
  - Must match `"dcid": 0` in the signaling `transport` object (omitting `dcid` triggers SCTP `AbortChunk` cause `12`).
- **Remote ICE / DTLS behavior:**
  - Server responds with `a=ice-lite` and `a=setup:active` (client initiates ICE connectivity checks and acts as DTLS passive/server or active depending on role negotiation).
  - Server publishes UDP host candidates on port `3478` and passive TCP host candidates on port `443`.
  - **STUN consent & RTP retransmit buffer:** Because the server is `a=ice-lite`, only client STUN binding requests rebuild relay forwarding state after a UDP relay drop (using the ICE ufrag routing hint). Set `aioice` consent cadence to `CONSENT_INTERVAL = 0.5` with `CONSENT_FAILURES = 60` (instead of defaults `5` / `6`) and expand `aiortc` `RTP_HISTORY_SIZE = 1024` (from `128`) so recovery completes within `<= 0.5 s` and NACK can refill short gaps.
  - DTLS 1.3 + `SRTP_AEAD_AES_256_GCM` is preferred.
- **Native Skydive WebRTC field trials:**
  ```text
  WebRTC-ForceDtls13/Enabled/
  WebRTC-Sctp-Snap/Enabled/
  WebRTC-IceHandshakeDtls/Enabled/
  WebRTC-ProbingScreenshareBwe/2.0,2875,80,40,-60,3/
  WebRTC-Pacer-PadInSilence/Enabled/
  WebRTC-Bwe-ProbingBehavior/min_packet_size:0/
  ```

## 4. `session` Configuration Schema

Recommended Linux bootstrap `session` object:

```json
{
  "type": "skydive",
  "dot_id": "<optional aeon_id from /backend-api/tbo/primary>",
  "context": "Screen: 1920x1080. Coordinates are pixels in the image.\nCursor motion\nThe Cursor speed preset at session start is fast. Fast moves immediately.\nOS: Linux (Hyprland / Wayland). Use Ctrl shortcuts (Ctrl+C, Ctrl+V, Ctrl+W, Ctrl+T, etc.).",
  "frame_telemetry": false,
  "computer": {
    "platform": "windows",
    "reasoning_effort": "high",
    "timing": {
      "sleep_mode": "relative",
      "client_monotonic": true,
      "client_action_freshness": true
    },
    "keyboard": {
      "keys": [
        "alt", "backspace", "ctrl", "delete", "down", "end", "enter", "escape",
        "f1", "f2", "f3", "f4", "f5", "f6", "f7", "f8", "f9", "f10", "f11", "f12",
        "home", "left", "pagedown", "pageup", "right", "shift", "space", "tab", "up", "win"
      ],
      "symbolic_hotkeys": []
    },
    "drawing": {
      "supported": ["box", "clear", "fill", "label", "line", "rect"]
    },
    "previews": ["label_text"],
    "command_extensions": ["confirm", "hangup"],
    "inspect": false
  },
  "tools": []
}
```

### Field Reference

- `type`: must be `"skydive"`.
- `computer.platform`: only `"macos"` and `"windows"` are accepted (`"linux"` returns `invalid_value`).
  - Use **`"windows"`** on Linux: defaults to standard PC keys (`alt`, `ctrl`, `win`, no macOS `cmd`/`option`/`fn`) and `symbolic_hotkeys: []`, so the model emits `ctrl+c` / `ctrl+v` / `alt+tab` / `win` natively instead of `cmd+c`.
  - Default `"macos"` keys: `["backspace","cmd","ctrl","delete","down","end","enter","escape","fn","home","left","option","pagedown","pageup","right","shift","space","tab","up"]`, `symbolic_hotkeys: ["spotlight"]`.
  - Default `"windows"` keys: `["alt","backspace","ctrl","delete","down","end","enter","escape","home","left","pagedown","pageup","right","shift","space","tab","up","win"]`, `symbolic_hotkeys: []`.
- `computer.keyboard.keys`: custom key list accepted; `f1`..`f12` (and up to `f20`, `help`) can be added and are echoed in `session.created`.
- `computer.keyboard.symbolic_hotkeys`: macOS-specific shortcuts (`"spotlight"`, `"space_left"`, `"space_right"`, etc.); server forces `[]` when `platform == "windows"`.
- `computer.reasoning_effort`: enum supports `none`, `xlow`, `low`, `medium`, `high`, `xhigh`, `2xhigh`, `3xhigh`, `max` (`xlow`, `high`, `3xhigh` live-verified).
- `computer.timing`:
  - `sleep_mode`: `"relative"` or `"elapsed_credit"`.
  - `client_monotonic`: `true` (client reports monotonic seconds in `computer.command.results`).
  - `client_action_freshness`: **`true` (mandatory; omitting causes `client_upgrade_required`)**.
- `computer.drawing`:
  - Client-accepted explicit `style_profile` values: **`"original"`** and **`"ink"`** only (`"amended"` is declared in the macOS client enum but rejected by the server with `invalid_session`).
  - Default vector profile (`style_profile: "original"`): `supported = ["box", "clear", "fill", "label", "line", "rect"]`.
  - Extended vector + canvas set (also stays `style_profile: "original"`): `["arc", "box", "canvas", "canvas.list", "circle", "clear", "fill", "label", "line", "platter", "polyline", "rect"]`.
  - Freehand ink profile: including `"ink"` in `supported` causes the server to switch to `style_profile: "ink"`, `supported: ["ink"]`, and `previews: []`.
  - Passing an unknown tool name or `"supported": []` does **not** disable drawing - the server falls back to the default 6-tool `"original"` set and keeps `"drawing"` in `capabilities`.
  - Named color palette: `["black", "blue", "cyan", "gray", "green", "orange", "primary", "purple", "red", "secondary", "white", "yellow"]` (commands also accept `#RRGGBB` and `#RRGGBBAA`).
- `computer.command_extensions`: `["confirm", "hangup"]`.
- `computer.previews`: `["label_text"]` (enables token-by-token `op: "begin"` -> `op: "delta"` -> `op: "ready"` streaming for `computer.label`).
- `computer.inspect`: boolean (enables `computer.inspect` / `computer.inspect.started`).
- `session.model` & speed tier:
  - `model` is the only model-selection wire field (invalid or unentitled slugs return `model_not_found`, `param: "session.model"`; omitting `model` uses the server default).
  - There is **no** separate speed-tier wire field (`session.model_speed`, `session.speed`, `session.service_tier`, `session.computer.model_speed`, `session.computer.speed` are all rejected with `invalid_session: Unsupported field`).
  - The macOS app queries Statsig (`POST https://ab.chatgpt.com/v1/initialize`, using the public client SDK key embedded in the macOS binary and `X-OpenAI-Authorization`) and reads dynamic config **`skydive-models`** (`options: [{id, label, caption, model}]`, `default`), matching option IDs `"fast"` / `"ultrafast"` and passing `option.model` as `session.model`. Other live Statsig dynamic configs include **`skydive-fps-cap`** (`{"fps": 30}`), **`skydive-guardian`** (`{"mode": "confession", "thresholds": {"guardian_external:deny": 0.2308}}`), and gate **`skydive-instant-typing`** (`true`).
- `session.audio` / `session.voice`: rejected (`Unsupported field in session.`). `session.input` must be an array of `{"type": "message", "role": ...}` items if provided.
- `context`: string, max **32,768 bytes** UTF-8. Standard Skydive context fragments:
  - Single display: `Screen: {W}x{H}. Coordinates are pixels in the image.`
  - Cursor pacing block:
    ```text
    Cursor motion
    The Cursor speed preset at session start is <deliberate|balanced|fast>. Use move X,Y [SPEED]. Omit SPEED to use the current preset. Balanced and deliberate use 5200 / 2600 desktop points per second. Ordinary moves on a local capture target use logarithmic timing calibrated to those rates at 600 points. Fast moves immediately.
    Specify SPEED to override the preset with a finite rate of at least 1 desktop point per second. Timed moves with an explicit SPEED use distance divided by speed. Ordinary pointer moves at rates above 5200 points per second move immediately.
    For a straight drag, hold the mouse button, send one timed move to the destination such as `move X,Y 1000`, then release. Skydive interpolates the path. Use waypoints for curved drags. Keep timing responsive for games and other time-sensitive controls.
    ```
  - Optional trailing lines: `\nDefault save folder: <path>`, `\nEnabled drawing tools: <list>. Only use enabled tools.`, `\n\nUser's custom instructions:\n<text>`.
  - Per-turn / dynamic state template used by Skydive:
    ```text
    Date: {date}
    Time: {time}
    Monotonic time: {monotonic_s}
    Frame time: {frame_time}
    Round-trip time: {rtt_s}
    Held modifiers: {modifiers}
    Confirmed commands:
    {recent_commands}
    ```
- `tools`: array of standard OpenAI function tool definitions:
  ```json
  [
    {
      "type": "function",
      "name": "tool_name",
      "description": "What this tool does",
      "parameters": { "type": "object", "properties": {}, "required": [] }
    }
  ]
  ```
  Server echoes accepted tool names in `session.created.session.tools` and invokes them via `tool.call` events over the data channel. Note: the server's strict schema validator rejects `"enum"` inside `session.tools[*].parameters.properties` (use `type` and `description` instead).
- Optional session persistence / telemetry fields: `model`, `dot_id`, `frame_telemetry` (bool), `history`, `state_snapshot` (max 7 MiB), `state_checkpoint`, `messages`, `submission_id`, `instant_connect`.

## 5. Video Pipeline Specification

### Vision Patch Grid & Resolution Budget

Skydive's vision model tokenizes video frames into **`32 x 32` pixel patches** (`ceil(W / 32) * ceil(H / 32)`).

| Parameter | Value | Notes |
| --- | --- | --- |
| Patch size | `32 x 32 px` | All resolution budgets are measured in 32x32 patches |
| Hard dimension bounds | Even integers, `>= 64 px`, `< 8192 px` | Max `255` patches (`8160 px`) per axis |
| Hard max total patches | `4096` patches (`0x1000`) | Hard validation ceiling |
| Default single-display budget | `2048` patches (`0x800`) | `1920x1080` = `60 x 34 = 2040` patches -> **fits 1:1 with zero downscaling** |
| Secondary / thumbnail display budget | `768` patches (`0x300`) | Used for compact / secondary displays in multi-monitor composites |

Scaling rule for displays exceeding `2048` patches (e.g. 1440p / 4K): uniformly scale `(src_w, src_h)` to the largest even `(w, h)` where `ceil(w/32) * ceil(h/32) <= 2048` (for 16:9, that is **`1920 x 1080`**; for 16:10, **`1792 x 1120`** = `56 x 35 = 1960` patches).

### Coordinate System

- All pointer and drawing coordinates emitted by the model are **exact encoded video frame pixels** (`0..W-1`, `0..H-1`), top-left origin `(0, 0)`.
- If the capture frame is downscaled from the native display resolution `(disp_w, disp_h)` to `(vid_w, vid_h)`, map model coordinates to display pixels via:
  - `x_disp = x_vid * (disp_w / vid_w)`
  - `y_disp = y_vid * (disp_h / vid_h)`
- Composite the system mouse cursor into the video stream (`skydive.compositeVideoCursor`) so the model gets closed-loop visual feedback on pointer position.

### H.264 Encoding & Bitrate Formula

| Setting | Value | Notes |
| --- | --- | --- |
| Codec | H.264 (`H264/90000`) | `profile-level-id=42e01f;packetization-mode=1;level-asymmetry-allowed=1` |
| Pixel format / color | `yuv420p` (NV12/I420), ITU-R 601-4 | Standard 8-bit 4:2:0 |
| Capture FPS | Default `60.0` (`0.2..1000.0`) | `2-15 fps` works well for low bandwidth; `30-60 fps` matches native macOS responsiveness |
| Quality multiplier | Default `1.0` (`0.1..4.0`) | `skydive.remoteQuality` |
| Average bitrate formula | `round(max(4 * W * H, 500_000) * max(fps, 60.0) / 60.0 * quality)` | Examples at `q=1.0`, `fps<=60`: `1920x1080 -> 8.29 Mbps`, `1280x720 -> 3.69 Mbps`, floor `500 kbps` |
| B-frames / reordering | Disabled (`bframes=0`) | Zero reordering latency |
| Max keyframe interval | `2.0 s` (`MaxKeyFrameIntervalDuration=2`) | Must also emit IDR on RTCP PLI/FIR |
| Slice count | **Single slice (`slices=1`)** | Multi-slice x264 triggers server `service_unavailable_error` |
| SEI NAL units (type `6`) | **Omit SEI (strip `libx264` default SEI)** | No SEI is sent by the release macOS binary; server derives `input_video_capture_ntp_ms` from RTCP SR (`client_wall_clock_and_webrtc_frame_time`). Properly framed `user_data_unregistered` SEI (NAL `0x06`, type `0x05`, 16B UUID, payload, `0x80` with `0x03` emulation-prevention bytes) is accepted cleanly, whereas malformed SEI without EPB silently breaks Annex-B decode |
| RTP payload max | **`<= 1050 bytes`** | Mandatory over WireGuard (`MTU 1280`) |
| RTCP SR NTP sync | Accurate wall-clock NTP timestamps | Server computes `input_video_capture_ntp_ms` from RTP/RTCP SR mapping |

Reference `x264` options (software fallback):

```text
preset=ultrafast, tune=zerolatency, profile=baseline (or high without B-frames),
level=3.1 (720p) / 4.0 (1080p), threads=1,
x264-params="threads=1:slices=1:bframes=0:repeat-headers=1:annexb=1:keyint=2*fps:min-keyint=2*fps:scenecut=0"
```

Drop any Annex-B NAL unit whose `(nal[0] & 0x1F) == 6` produced by `libx264`.

## 6. Audio Pipeline Specification

Skydive voice is **client microphone input -> desktop actions output** (one-way audio in). Although the server SDP answer declares `m=audio` `a=sendrecv` with an SSRC (`cname:realtimeapi`), the server streams **no** return audio RTP packets and the macOS binary has no audio playout implementation (`DirectAudioDevice` only calls `deliverRecordedData`; no `getPlayoutData`, `startPlayout`, or `initializePlayout` stubs exist).

- **WebRTC codec:** Opus `48000 Hz` (`opus/48000/2`, `minptime=10;useinbandfec=1`). Both stereo 20 ms (~134 kbps during speech) and mono 32 kbps with in-band FEC are accepted on the same negotiated PT.
- **Native macOS audio device format:** `48 kHz`, 2 channels, non-interleaved Float32 PCM (`Skydive audio requires 48 kHz stereo PCM.`), rejecting single buffers > `9600` frames; local backlog alarm at `30 * 48000` frames.
- **Opus packet durations supported:** `2.5 ms`, `5.0 ms`, `10.0 ms`, `20.0 ms` (`skydive.opusPacketMilliseconds`).
- **Voice activation is the RTP stream itself:**
  - Sending spoken Opus audio with **zero** DataChannel messages triggers live model actions (including mid-sentence overlap - actions can arrive ~60 ms before the user finishes speaking, or ~440 ms after short utterances).
  - Both continuous silence padding and sending RTP only during speech (inactive/DTX between utterances) work.
  - The macOS client initializes the audio RTP sender inactive (`setIsActive: false`), activates it on the first microphone buffer when voice is on and composer is unfocused, and sends `{"type":"audio_clear"}` (raw JSON, no `event_id` required, though accepted with or without `event_id`) to clear client-side outbound audio state when muted/paused.
  - Local macOS settings strings `voice.startPrompt` (`"Audio input active."`), `voice.stopPrompt` (`"Audio input inactive."`), and `audioTurnPrompt` (`"(audio chunk)"`) are **not** wire requirements.
- **Stock Python `aiortc` works concurrently with 50 pps Opus + H.264 video + SCTP** once the uplink UDP path passes >30 pps without drops (0% loss, ~0.6 ms jitter over the US exit proxy).

## 7. `SkydiveEvents/1` DataChannel Wire Protocol

- All messages are UTF-8 JSON sent on pre-negotiated SCTP DataChannel `id=0` (`ordered=true`).
- Hard max event size: **65,536 bytes** (memory/attachment transfers chunk beneath this ceiling).
- **Mandatory client envelope rule:** every client -> server event MUST include `"type"` and `"event_id"` (UUID string). Omitting `"event_id"` returns `error.code = "invalid_event"`.

### Client -> Server Events

1. **`input.text.append`** (max `8,192` bytes text):
   ```json
   {
     "type": "input.text.append",
     "event_id": "<uuid>",
     "text": "Click the red button on screen.",
     "source": "typed",
     "submission_id": "<uuid>"
   }
   ```
   `source` is `"typed"` or `"spoken_summary"` (max 512 UTF-8 bytes for spoken summary). Server replies with `input.accepted`.

2. **`computer.command.results`**:
   ```json
   {
     "type": "computer.command.results",
     "event_id": "<uuid>",
     "results": [
       {
         "command_id": "cmd_...",
         "status": "succeeded",
         "timestamp": 2846294.678107,
         "code": "<optional error code when failed>"
       }
     ],
     "held_modifiers": ["ctrl"]
   }
   ```
   - `status`: `"succeeded"` | `"failed"` | `"skipped"`.
   - `timestamp`: client monotonic clock in seconds (float), matching `session.computer.timing.client_monotonic = true`.
   - `held_modifiers`: optional list of currently depressed modifier keys.
   - **Important ack constraints:**
     - Sending a plain-string `output` field on `computer.inspect` results is rejected (`invalid_event`); a plain `{command_id, status, timestamp}` ack (no `output`) is accepted and stops `computer.inspect.started` polling. The native macOS inspect payload uses a structured accessibility object (`elements`/`subtree`/`tree`/`lineageID`), not a raw string.
     - Do **not** ack `computer.confirm` as a normal `status: "succeeded"` command result (returns `invalid_result: Unexpected command result output.`); `computer.confirm` is an interactive user-review gate resolved by user input or `computer.confirm.cancel`.

3. **`computer.input.nack`** (sent when local user input conflicts with / interrupts model commands):
   ```json
   {
     "type": "computer.input.nack",
     "event_id": "<uuid>",
     "observed_at_ntp_ms": 4006316013182,
     "code": "<conflict code>",
     "command_id": "cmd_...",
     "message": "Blocked or interrupted by user input.",
     "held_modifiers": []
   }
   ```

4. **`tool.result.submit`** (reply to `tool.call`):
   ```json
   {
     "type": "tool.result.submit",
     "event_id": "<uuid>",
     "call_id": "call_...",
     "status": "succeeded",
     "output": "<stringified result or error>"
   }
   ```
   `status` is `"succeeded"` or `"failed"`. Server replies with `input.accepted`.

5. **`audio_clear`**: `{"type": "audio_clear"}` (raw JSON accepted with or without `event_id`; signals client outbound mic audio clear).

6. **`telemetry.report`**:
   ```json
   {
     "type": "telemetry.report",
     "event_id": "<uuid>",
     "records": [
       {
         "type": "startup | first_accepted_token | command | guardian",
         "observed_at_ntp_ms": 4006316013182,
         "data": { ... }
       }
     ]
   }
   ```
   - `startup.data`: `{offerToChannelOpen, channelOpenToSessionCreated}`
   - `command.data`: `{command_id, input_video_capture_ntp_ms, capture_to_ready_ms, ready_to_start_ms, execution_ms}`
   - `guardian.data`: `{check_id, client_wait_ms}`

7. **Memory / History responses** (optional, only if `session.history` / `state_snapshot` is enabled): `memory.history.page`, `memory.attachment.chunk`, `memory.attachment.unavailable`.

### Server -> Client Events (All 17 Types)

| `type` | Key Fields | Meaning |
| --- | --- | --- |
| `session.created` | `session` (negotiated `id`, `computer`, `tools`) | Session ready; start streaming media & inputs |
| `session.closed` | `reason` (`server_closed` \| `client_closed` \| `expired` \| `protocol_error`) | Terminal session close |
| `error` | `error: {type, code, message, param}` | Protocol, validation, or server error |
| `input.accepted` | `client_event_id`, `delivery` (`"inference_transport"`) | Acknowledges `input.text.append` or `tool.result.submit` |
| `computer.commands` | `batch_seq`, `updates: [{op, command_id, input_video_capture_ntp_ms, command, preview, append, field, command_type}]` | Batched command stream (`op`: `begin` \| `delta` \| `ready` \| `cancelled`) |
| `computer.label.updated` | `label_id`, `title` / text fields | Incremental streaming label/status update |
| `computer.safety.started` | `check_id` | Guardian safety review started |
| `computer.safety.finished` | `check_id`, `outcome` (`allowed` \| `blocked` \| `cancelled` \| `unavailable`), `explanation` | Guardian safety review result |
| `computer.inspect.started` | `input_video_capture_ntp_ms` (no `command_id`) | Accessibility/UI inspection pending (emitted once per video frame until acked or timed out) |
| `tool.call` | `call_id`, `name`, `arguments`, `input_video_capture_ntp_ms` | Custom function tool invocation |
| `telemetry.frame` | `frame_id`, `input_video_capture_ntp_ms`, `metrics: {service, engine}`, `frame_token_totals: {input_tokens, output_tokens}` | Per-frame latency & token telemetry (server/account-gated; `frame_telemetry: true` is accepted without error) |
| `memory.history.request` | `origin_revision`, `page_index`, `stream` | Server requests history page |
| `memory.attachment.request` | `transfer_id`, `attachment_id`, `update_id` | Server requests attachment transfer |
| `memory.attachment.chunk` | `transfer_id`, `attachment_id`, `index`, `count`, `data` | Attachment transfer chunk |
| `memory.attachment.unavailable` | `transfer_id`, `attachment_id` | Missing attachment notice |
| `memory.update` | `update` (task/file/item mutations), `state_revision` | Task-memory state mutation |
| `memory.update.chunk` | `chunk: {update_id, index, count, data}` | Chunked task-memory mutation |

Execute commands only when `update.op == "ready"` (in `batch_seq` / array order), and reply with `computer.command.results` (except interactive `computer.confirm`). When `previews: ["label_text"]` is enabled, `computer.label` streams as:
1. `op: "begin"` with `command_type: "computer.label"`, `input_video_capture_ntp_ms`, and `preview: {"at": [x, y], "style": {...}}`
2. Zero or more `op: "delta"` updates with `field: "text"` and `append: "<token>"`
3. Final `op: "ready"` with the complete `command` object (and optional `drawing_id`). Drop if `op == "cancelled"`.

## 8. Complete `computer.*` Command Reference (All 33 Commands)

All commands arrive inside `computer.commands.updates[i].command` with `"type"` prefixed by `"computer."` (except `task.*` which use `"task.<verb>"`).

**Coordinate representation difference:**
- Pointer `computer.move` uses object coordinates: `"x": {"absolute": n}` or `{"relative": dx}` and `"y": {"absolute": n}` or `{"relative": dy}`.
- Drawing and confirmation commands (`box`, `rect`, `fill`, `line`, `platter`, `circle`, `arc`, `polyline`, `label`, `confirm`) use **`[x, y]` 2-element arrays** (e.g. `"from": [850, 144]`, `"at": [940, 115]`).

### Pointer & Mouse

| Wire `type` | JSON Parameters | Semantics |
| --- | --- | --- |
| `computer.move` | `x: {"absolute": n}` or `{"relative": dx}`, `y: {"absolute": n}` or `{"relative": dy}` (optional `speed` override in desktop pts/s) | Move cursor in picture coordinates (absolute clamped to frame; relative adds offset) |
| `computer.click` | `button: "left" \| "right" \| "middle"` | Click at current pointer position |
| `computer.drag` | `button: "left" \| "right" \| "middle"` (optional `from`/`to` in legacy syntax) | Presses and holds `button` at current cursor; model then emits one or more `computer.move` commands followed by `computer.release` |
| `computer.scroll` | `dy: int`, `dx: int` | Pixel scroll (`dy < 0` scrolls down, `dy > 0` scrolls up) |
| `computer.angle` | `degrees: number` (`-360..360`) | Pointer heading/rotation angle (used for directional/game/stylus controls) |

### Keyboard & Held Input

| Wire `type` | JSON Parameters | Semantics |
| --- | --- | --- |
| `computer.press` | `key: "<key_name>"` **or** `character: "<single_char>"` | Press and release a named key (from `session.computer.keyboard.keys`) or literal character |
| `computer.hold` | `key: "<key_name>"` **or** `button: "left" \| "right" \| "middle"` | Hold down a key (modifier or regular) or mouse button until `computer.release` |
| `computer.release` | *(none)* | Release all currently held keys and mouse buttons |
| `computer.text` | `text: "<string>"` | Type literal UTF-8 text string |
| `computer.hotkey` | `name: "<symbolic_hotkey>"` | Invoke named OS symbolic hotkey (macOS only; unused when `symbolic_hotkeys: []`) |

### Timing, Session Control, Confirmation & Inspection

| Wire `type` | JSON Parameters | Semantics |
| --- | --- | --- |
| `computer.sleep` | optional `ms: number` (float, e.g. `1000.0`) | Pause execution for `ms` milliseconds (see `sleep_mode` below) |
| `computer.wait` | `timestamp: number` | Wait until client monotonic clock reaches `timestamp` (seconds) |
| `computer.confirm` | `ms: number`, `at: [x, y]`, optional `action: string`, `title`, `text` | Interactive click-pacing confirmation review at `[x, y]` for `ms` ms (do not ack as a standard command result) |
| `computer.confirm.cancel` | *(none)* | Cancel an active confirmation review |
| `computer.stop` | *(none)* | Signal task completion / pause execution |
| `computer.hangup` | *(none)* | End session cleanly |
| `computer.inspect` | *(none)* | Capture structured accessibility / UI tree snapshot (server emits `computer.inspect.started` each frame until acked) |

### Vector Overlay Drawing & Canvases

Common optional fields across vector drawing commands:
- `style: {color?: string, fill?: string, stroke?: string, width?: number, text_style?: string}`
- `drawing_id?: string` (unique identifier for updating/clearing)
- `canvas_id?: string` (target canvas window; omit for main desktop overlay)

| Wire `type` | JSON Parameters | Semantics |
| --- | --- | --- |
| `computer.box` | `from: [x1, y1]`, `to: [x2, y2]`, `style`, `drawing_id`, `canvas_id` | Axis-aligned stroked/filled box |
| `computer.rect` | `from: [x1, y1]`, `to: [x2, y2]`, `style`, `drawing_id`, `canvas_id` | Rectangle annotation |
| `computer.fill` | `from: [x1, y1]`, `to: [x2, y2]`, `style`, `drawing_id`, `canvas_id` | Filled rectangle region |
| `computer.line` | `from: [x1, y1]`, `to: [x2, y2]`, `style`, `drawing_id`, `canvas_id` | Line segment |
| `computer.platter` | `from: [x1, y1]`, `to: [x2, y2]`, `radius?: number`, `style`, `drawing_id`, `canvas_id` | Rounded glass/tinted backing platter |
| `computer.circle` | `center: [cx, cy]`, `radius: number`, `style`, `drawing_id`, `canvas_id` | Circle annotation |
| `computer.arc` | `center: [cx, cy]`, `radius: number`, `start_degrees: number`, `end_degrees: number`, `style`, `drawing_id`, `canvas_id` | Circular arc |
| `computer.polyline` | `points: [[x, y], ...]`, `style`, `drawing_id`, `canvas_id` | Multi-segment path (`>= 2` points) |
| `computer.label` | `at: [x, y]`, `text: string`, `style`, `drawing_id`, `canvas_id` | Text callout label at anchor point |
| `computer.annotations.clear` | optional `drawing_id`, `canvas_id` | Clear one drawing, one canvas, or all annotations |
| `computer.canvas` | `action: string`, `canvas_id: string`, optional `origin: [x, y]`, `size: [w, h]`, `title: string` | Create/manage floating drawing canvas window |
| `computer.canvas.list` | *(none)* | Query open canvas windows |

### Ink Engine (when `drawing.style_profile == "ink"`)

| Wire `type` | JSON Parameters | Semantics |
| --- | --- | --- |
| `computer.ink` | `tool` (`pen`, `pen2`..`pen7`, `bg`, `eraser`, `selection`, `text1`), `gesture` (`stroke`, `hold`, `lift`, `move`, `down`, `on`, `off`, `copy`, `cut`, `paste`), `color?`, `size?`, `speed?`, `points?`, `text?` | Freehand raster ink stroke, background marker, selection clipboard, or ink text |

### Task Lifecycle (when Task State v2 is active)

| Wire `type` | JSON Parameters | Semantics |
| --- | --- | --- |
| `task.activate` | `task_id: int` | Switch active task |
| `task.dismiss` | `task_id: int` | Dismiss queued task |
| `task.finish` | `task_id: int` | Mark task complete |

## 9. Action Timing, Cursor Pacing & Freshness Semantics

- **Cursor speed presets:**
  - `deliberate`: **`2600`** desktop points/second
  - `balanced`: **`5200`** desktop points/second
  - `fast`: immediate teleport (0 ms interpolation)
  - Ordinary local moves use logarithmic timing calibrated to `2600` or `5200` pts/s at a reference distance of `600` points. Explicit `SPEED` overrides use linear `duration = distance / speed`, and any speed `> 5200` pts/s moves immediately.
- **Typing & quiet period defaults (exact binary defaults):**
  - `skydive.textEventMilliseconds`: **`0.25 ms`** between text events
  - `skydive.pointerQuietPeriodMilliseconds`: **`0.0 ms`**
  - `skydive.keyboardQuietPeriodMilliseconds`: **`0.0 ms`**
  - `skydive.clickQuietPeriodMilliseconds`: **`0.0 ms`**
  - `skydive.rasterSpeedMultiplier`: **`4.0x`** (drawing playback speed)
- **`sleep_mode`:**
  - `"relative"`: sleep the full `ms` requested by `computer.sleep`.
  - `"elapsed_credit"`: credit time already elapsed since the previous frame/command against `computer.sleep`, reducing dead time on high-latency links.
- **`client_action_freshness` & user-input conflict guard:**
  - Track held keys/buttons locally; always release them on `computer.release`, on session close, or on human input interruption.
  - If the human moves the physical mouse or types during agent execution, pause/cancel pending commands, release agent-held modifiers/buttons, and emit `computer.input.nack` with `held_modifiers`.
  - Track `input_video_capture_ntp_ms` on incoming commands; after executing a command that changes visual state, ensure a fresh encoded frame is transmitted and report exact client monotonic `timestamp` in `computer.command.results`.

## 10. 1-to-1 Linux (Wayland / Hyprland) Implementation Blueprint

| Subsystem | macOS Skydive | 1-to-1 Linux / Hyprland Equivalent |
| --- | --- | --- |
| **Network egress** | Direct / proxy | Via US exit proxy (`<proxy_host>:1080`): HTTP CONNECT for signaling + SOCKS5 UDP ASSOCIATE (or client-side `sing-box` TUN) with RTP MTU `<= 1050 B` |
| **WebRTC stack** | Native `libwebrtc` (`LiveKitWebRTC`) | **`pion/webrtc` (Go)**, **`webrtc-rs` (Rust)**, GStreamer `webrtcbin`, or Python `aiortc` (verified working concurrently with 50 pps Opus + H.264 + SCTP; native stacks recommended for 60 fps hardware H.264 CPU efficiency) |
| **Screen capture** | `ScreenCaptureKit` (`SCStream`) + cursor composite | `xdg-desktop-portal` ScreenCast (PipeWire stream with `cursor_mode=embedded`) or `hyprland-toplevel-export` / `wlr-screencopy`; scale to `<= 2048` 32x32 patches (`1920x1080` native 1:1 on 1080p) |
| **H.264 encode** | `VideoToolbox` low-latency, `bframes=0`, 2s IDR, custom bitrate formula | VAAPI (`h264_vaapi`) / NVENC (`h264_nvenc`) / `libx264` with `slices=1`, `bframes=0`, `keyint=2*fps`, `repeat-headers=1`, **SEI NAL type 6 stripped**, exact bitrate formula |
| **Pointer & drag injection** | `CGEvent` / `IOHIDMouse` | Kernel **`uinput`** virtual mouse (`ABS_X`/`ABS_Y` + `REL_X`/`REL_Y` + `REL_WHEEL`/`REL_HWHEEL` + `BTN_LEFT`/`RIGHT`/`MIDDLE`) or `ydotool` / `hyprctl dispatch movecursor` (Note: `uinput` handles `hold`/`drag`/`scroll`/`move` smoothly across all Wayland apps and games) |
| **Keyboard & text injection** | `CGEventKeyboard` + layout mapping | `uinput` virtual keyboard for `press`/`hold`/`release` (mapping `"win"` -> `KEY_LEFTMETA`, `"ctrl"` -> `KEY_LEFTCTRL`, `"alt"` -> `KEY_LEFTALT`, `f1..f12`, etc.) + **`wtype`** (Wayland `zwp_virtual_keyboard_v1`) or clipboard paste for arbitrary UTF-8 `computer.text` |
| **Audio I/O** | `DirectAudioDevice` 48 kHz stereo PCM (mic capture only; no playout) | PipeWire `48000 Hz` mic capture -> WebRTC Opus `48000/2` (`20 ms` frames, FEC on; stereo or mono 32 kbps both accepted); send `{"type":"audio_clear"}` on mute/pause. No audio playback path is needed |
| **Drawing & platter overlay** | Transparent click-through `NSPanel` | Optional `gtk4-layer-shell` fullscreen transparent click-through overlay (`layer=overlay`, empty input region) rendering `[x, y]` vector commands (`box`, `rect`, `fill`, `line`, `circle`, `arc`, `polyline`, `label`, `platter`, `ink`); note that `drawing` cannot be disabled server-side, so headless harnesses should ignore or log drawing commands and ack them `succeeded` |
| **Accessibility (`inspect`)** | macOS `AXUIElement` tree | Optional AT-SPI2 (`pyatspi` / D-Bus `org.a11y.Bus`) + `hyprctl clients -j` window tree (note: plain-string `output` is rejected by `/realtime/sd`; leave `inspect: false` unless matching the structured accessibility schema or acking plainly) |
| **Custom tools (`session.tools`)** | Supported natively over `tool.call` / `tool.result.submit` | Register fast native Linux tools (`hyprctl` workspace/window control, clipboard read/write, shell/file helpers) so the model isn't limited to raw pixel clicks when deterministic OS control is faster |
| **Safety / kill switch** | Double-Escape / stop shortcut + user-input monitor | Global `evdev` monitor on physical keyboard/mouse: pause & send `computer.input.nack` on human movement, release all virtual held keys on double-Escape or disconnect |
