# OpenAI Skydive - Protocol & Binary Research

Research notes, live WebRTC probe tooling, and a full 1-to-1 Linux harness replication specification ([`LINUX_HARNESS_SPEC.md`](./LINUX_HARNESS_SPEC.md)) for **OpenAI Skydive** (released December 14, 2026). No OpenAI binaries are bundled in this repository; run `scripts/fetch_skydive.py` to pull them locally from OpenAI's public Sparkle update feed.

## What Skydive Is

Skydive is OpenAI's real-time desktop computer-use mode inside the ChatGPT macOS app. It is not a new base model - it runs **GPT-6.1 Terra** in a continuous, full-duplex streaming loop instead of request-response screenshot polling, paired with a native Swift/macOS client (`Skydive.app`), an optimized inference stack, and synchronous in-path safety checks.

- **Old computer-use loop:** `request screenshot -> wait -> decide -> execute action -> request next screenshot`.
- **Skydive loop:** Streams live H.264 desktop video (continuing even while actions execute) and 48 kHz Opus microphone audio (fed into Terra as native audio tokens) over WebRTC, while receiving UI commands back over the WebRTC data channel. Perception, reasoning, and action overlap, so the model sees click effects without requesting a new capture and can start acting before the user finishes speaking.
- **Synchronous safety stack:** Because streaming removes natural turn pauses, OpenAI runs a two-tier synchronous gate before responses or actions execute: enlarged real-time activation probes on Terra's internals (Tier 1), escalating flagged items to a low-latency reasoning check (Tier 2), plus confirmation pauses on consequential actions (e.g. sending messages, permanent deletion).

### Benchmarks (OpenAI Reported)

| Benchmark | Prior ChatGPT Computer Use (GPT-6.1 Terra, Fast tier) | Skydive Default | Skydive Fastest (Pro 500) |
|---|---:|---:|---:|
| Moving-target see-and-click mean latency | 4,656 ms | 276 ms (17x) | 178 ms (26x, >300 clicks/min) |
| OSWorld 2.1 end-to-end desktop tasks | ~11 min/task | ~2 min/task (~5.5x, similar accuracy) | Not broken out separately |

- **Fastest** is a Pro 500 **model-speed** setting, separate from the client's **Action speed** slider (`Deliberate` / `Balanced` / `Fast`). OpenAI's estimated weekly Pro 500 allowance is **25 h on Default vs. 2.7 h on Fastest** (~9x compute burn).
- **Eligibility at launch (2026-12-14):** macOS only (Apple Silicon, macOS 26.0+), rolling out gradually to **Pro 100/200/500** and **Business Premium**. 

---

## Analyzed macOS Build

Extracted via HTTP Range requests from OpenAI's Sparkle update feed:

- **Sparkle appcast:** `https://persistent.oaistatic.com/codex-app-prod/appcast.xml`
- **Archive:** `https://persistent.oaistatic.com/codex-app-prod/ChatGPT-darwin-arm64-26.1212.21740.zip` (718 MB full zip; `Skydive` + `app.asar` are ~16.5 MB compressed)
- **Host app:** `ChatGPT.app` (`com.openai.codex`, `26.1212.21740`, version `41015`) - gates install on Statsig flag `codex-app-skydive` and copies/verifies `Skydive.app` at `~/.codex/skydive/Skydive.app` using `codesign` CDHash checks; communicates settings over a Unix socket (`/tmp/codex-skydive-*/settings.sock`)
- **Skydive binary:** `Skydive.app/Contents/MacOS/Skydive` (`com.openai.sky.dive`, `26.1213.1002518`, build `1002518`, commit `8669f6d18f21afd95f8c96c3555a3cce6f89c687`, `LSMinimumSystemVersion` `26.0`, unsandboxed arm64 Mach-O)
- **Bundled third-party library:** `LiveKitWebRTC.framework` (only bundled third-party framework)

---

## Authentication & Client-Side Checks

From static disassembly of `binaries/Skydive`:

- **Token source:** `Skydive` does not implement its own OAuth or cookie login. It spawns the bundled `codex` CLI (`codex app-server`), calls JSON-RPC `initialize`, `configRequirements/read`, and `getAuthStatus` (and `account/login/start` when signed out), and pulls:
  - `authToken` - the standard Codex / ChatGPT OAuth Bearer access token (`authMethod` must be `chatgpt` / `chatgptAuthTokens`; API-key mode is rejected with `"Codex is using an API key"`).
  - `chatgpt_account_id` - parsed from the JWT `https://api.openai.com/auth` claim.
- **No Apple/device attestation or anti-bot headers:** Linked frameworks and binary strings contain zero references to `DeviceCheck`, `AppAttest`, `Sentinel`, `Turnstile`, or `Arkose`.
- **Keychain usage:** `SecItemAdd` / `SecItemCopyMatching` is only used for local `SkydiveHelper` enrollment (`enrolledAgent` / `registeredAgentBundle`), not backend authentication.
- **Cookies:** Explicitly disabled (`URLRequest.httpShouldHandleCookies = false`) on the `tbo/primary` request.

---

## Network Requirement (US Exit Proxy)

Outside the US, route all signaling and WebRTC traffic through a US exit proxy (for example, a small US VPS running `sing-box` with a mixed HTTP + SOCKS5 `UDP ASSOCIATE` inbound over WireGuard):

- **HTTP / HTTPS / WS:** `http://<proxy_host>:<proxy_port>` (default `127.0.0.1:1080`, override via `--proxy-host` / `SKYDIVE_PROXY_HOST`)
- **SOCKS5 (TCP + UDP for WebRTC):** `socks5h://<proxy_host>:<proxy_port>`

---

## Backend Endpoints & HTTP Headers

All 47 `URLRequest.setValue(_:forHTTPHeaderField:)` call sites in `binaries/Skydive` were audited. Non-Statsig backend calls share a base request builder (`0x10029ee00..0x10029f170`) that sets:

```http
Authorization: Bearer <codex-oauth-access-token>
ChatGPT-Account-ID: <chatgpt_account_id>
User-Agent: Skydive/1.0 (macOS)
OAI-Client-Version: 26.1213.1002518
```

### 1. WebRTC Signaling & Session Creation - `POST https://chatgpt.com/realtime/sd`

- Internally configured with custom scheme `https+skydive-v1://chatgpt.com/realtime/sd` (converted to `https://` before sending).
- **Headers** (on top of base request):
  - `Authorization: Bearer <codex-oauth-access-token>`
  - `ChatGPT-Account-ID: <chatgpt_account_id>`
  - `User-Agent: Skydive/1.0 (macOS) SkydiveEvents/1`
  - `OAI-Client-Version: 26.1213.1002518`
  - `Content-Type: application/json`
  - Note: `X-Skydive-Preview` exists as a string constant at `0x100b73c68`, but its accessor has zero callers in the release binary.
- **Request JSON body** (assembled at `0x100b89540..0x100b8ae00`, max 10 MiB total offer, max 8 MiB bootstrap session):
  ```json
  {
    "session": {
      "type": "skydive",
      "computer": {
        "platform": "macos",
        "reasoning_effort": "high",
        "timing": {
          "sleep_mode": "relative",
          "client_monotonic": true,
          "client_action_freshness": true
        }
      },
      "dot_id": "<optional aeon_id from tbo/primary>"
    },
    "transport": {
      "type": "webrtc",
      "dcid": 0,
      "sdp": "<local WebRTC SDP offer>",
      "instant_connect": true
    }
  }
  ```
  - Additional optional `session` / `session.computer` keys observed in `0x100b89540..0x100b8a950`: `command_extensions`, `keyboard`, `symbolic_hotkeys`, `drawing`, `previews`, `inspect`, `frame_telemetry`, `model`, `history`, `state_checkpoint`, `context`, `input`, `state_snapshot`; `sleep_mode` supports `"relative"` or `"elapsed_credit"`.
  - `transport.dcid` (`0`) binds the server's `SkydiveEvents/1` stream to the client's pre-negotiated SCTP data channel (`channelId = 0`).
  - `transport.instant_connect` is optional (`0x100b8ac98`).
- **Response:** `HTTP/2 201` JSON containing `{"session": {"id": "rtc_..."}, "transport": {"type": "webrtc", "sdp": "<SDP answer>"}}`; checks response header `OpenAI-Cache-Expires-At` for pre-reserved WebRTC/STUN offers (cached encrypted in local SQLite table `rtc_reservation`, label `"Skydive WebRTC reservation v1"`).
- **Known error code handling (`0x100bb7b40`):** Explicitly matches `error.code == "forbidden"` (`SKYDIVE_SESSION_ISSUE_TRANSCEIVER_FORBIDDEN`).

### 2. Primary Dot / Aeon Lookup - `GET https://chatgpt.com/backend-api/tbo/primary`

- **Headers (`0x10029fa90..0x10029fbe0`):**
  - `Authorization: Bearer <codex-oauth-access-token>`
  - `ChatGPT-Account-ID: <chatgpt_account_id>`
  - `X-OpenAI-Product-Sku: aeon`
  - `Accept: application/json`
  - `User-Agent: Skydive/1.0 (macOS)`
  - `OAI-Client-Version: 26.1213.1002518`
  - `httpShouldHandleCookies = false`
- **Response:** JSON with `selection` (`available`, `aeon_id`, `thread_id`, `generation`, `selected_at`, `messaging_room_id`) and `profile` (`id`, `display_name`, `avatar_url`). Cached under `Library/Caches/PrimaryDots`.

### 3. Usage / Rate-Limit Check - `GET https://chatgpt.com/backend-api/wham/usage`

- **Headers (`0x10001609c..0x100016354`):**
  - `Authorization: Bearer <codex-oauth-access-token>`
  - `ChatGPT-Account-ID: <chatgpt_account_id>`
  - `originator: Codex Desktop`
  - `OAI-App-Brand: codex` (server validator accepts `'codex'` or `'chatgpt'`)
  - `x-openai-codex-pricing-chooser: 1`

### 4. Other Endpoints in Binary

- `POST https://chatgpt.com/backend-api/conversation/voice/skydive/feedback/complete` - session feedback (`ChatGPT-Account-Id`).
- `https://ab.chatgpt.com`, `https://chatgpt.com/ces/v1/rgstr`, `https://featureassets.org/v1/initialize`, `https://prodregistryv2.org/v1/rgstr`, `https://statsigapi.net/v1/sdk_exception` - Statsig feature gates & telemetry.
- `https://cloudflare-dns.com/dns-query` - DoH lookup.

---

## WebRTC, Media, and `SkydiveEvents/1` Data Channel

### Media & WebRTC Configuration

- **Video:** Apple `ScreenCaptureKit` -> `VideoToolbox` hardware H.264 encoder (`ExternalScreenEncoderFactory`, `ExternalScreenFrame`, SDP params `profile-level-id`, `packetization-mode`, `level-asymmetry-allowed`), timestamped frames (`webrtc_frame_timestamp_ns`, `source_capture_time_us`).
- **Audio:** `CoreAudio` -> custom `DirectAudioDevice` (`LKRTCAudioDevice`) requiring **48 kHz stereo PCM**, encoded as **Opus**.
- **Data channel (`0x100bd5cc0..0x100bd5d04`):** Pre-negotiated SCTP channel (`LKRTCDataChannelConfiguration`: `isNegotiated = true`, `channelId = 0`, label `""`), paired with `"dcid": 0` in `POST /realtime/sd`.
- **WebRTC field trials (verbatim string at `0x100ecd220`):**
  ```text
  WebRTC-ForceDtls13/Enabled/WebRTC-Sctp-Snap/Enabled/WebRTC-IceHandshakeDtls/Enabled/WebRTC-ProbingScreenshareBwe/2.0,2875,80,40,-60,3/WebRTC-Pacer-PadInSilence/Enabled/WebRTC-Bwe-ProbingBehavior/min_packet_size:0/
  ```
  Enables DTLS 1.3, SCTP SNAP (0-RTT data channel setup), ICE-piggybacked DTLS handshake, and screenshare bandwidth probing.

### `SkydiveEvents/1` Data-Channel Protocol (Static String Map)

- **Size limits:** single data-channel event max `65,536` bytes; user input max `8,192` bytes; application context max `32,768` bytes; task snapshot max `7 MiB`; bootstrap session max `8 MiB`; total offer max `10 MiB`.
- **Lifecycle / control events:**
  - `session.created` (must match WebRTC answer)
  - `computer.commands`, `computer.command.results`, `computer.input.nack`
  - `computer.safety.started`, `computer.safety.finished`
  - `{"type":"audio_clear"}`
  - `memory.history.request`, `memory.history.page`
  - `memory.attachment.request`, `memory.attachment.chunk`, `memory.attachment.unavailable`
  - `annotations.clear`
- **Command verbs found in binary (`0x100ecc06b..0x100ecc145` & `0x100ecbee2..0x100ecbf3f`):**
  - Pointer & keyboard: `click`, `drag`, `move`, `down`, `lift`, `hold`, `scroll`, `type`, `press`, `hotkey`, `paste`, `copy`, `cut`
  - Navigation & session: `launch`, `spotlight`, `space_left`, `space_right`, `sleep`, `wait`, `stop`, `hangup`, `release`, `inspect`, `screenshot`
  - Safety / confirmation: `confirm` (takes positive `ms` duration + `x,y`), `confirm.cancel`
  - Overlay / drawing: `canvas`, `canvas.list`, `ink`, `stroke`, `pen3`, `pen5`, `pen7`, `eraser`, `box`, `fill`, `line`, `arc`, `polyline`, `angle`
  - Task state: `task.activate`, `task.dismiss`, `task.finish`
- **Local macOS input paths:** Quartz events (including app-targeted), IOKit HID events, and macOS Accessibility actions.

---

## Live Probe Results (2026-12-15)

Tested via a US exit proxy (`http://<proxy>:1080` for HTTPS signaling and `socks5h://<proxy>:1080` UDP ASSOCIATE for WebRTC media/data) using an eligible ChatGPT OAuth access token + `chatgpt_account_id`:

1. **`GET https://chatgpt.com/backend-api/tbo/primary`** -> **HTTP/2 200 OK**
   - Returned `selection.available: true`, `aeon_id`, `thread_id`, and `profile` metadata.
   - Confirmed the Codex OAuth Bearer token and headers pass Cloudflare and OpenAI auth cleanly with no cookies or Mac attestation.
2. **`GET https://chatgpt.com/backend-api/wham/usage`** -> **HTTP/2 200 OK**
   - Returned `plan_type`, weekly `rate_limit`, and `model_usage` metadata.
3. **`POST https://chatgpt.com/realtime/sd`** with `transport.type = "sdp"` -> **HTTP/2 400**
   ```json
   {
     "error": {
       "message": "Only the webrtc transport is supported.",
       "type": "invalid_request_error",
       "code": "invalid_value",
       "param": "transport.type"
     }
   }
   ```
4. **`POST https://chatgpt.com/realtime/sd`** with `transport.type = "webrtc"`, `transport.dcid = 0`, and an Opus + H.264 + SCTP SDP offer -> **HTTP/2 201**
   - Returned `session.id` (`rtc_<session_id>`) and a live `a=ice-lite` / `a=setup:active` SDP answer (`BUNDLE 0 1 2`):
     - `mid:0` audio: `sendrecv`, `opus/48000/2` (`cname:realtimeapi`)
     - `mid:1` video: `recvonly`, `H264/90000` (`profile-level-id=42e01f`)
     - `mid:2` application: `sendrecv`, `UDP/DTLS/SCTP webrtc-datachannel` (`sctp-port:5000`)
     - ICE candidates: 4 UDP host candidates on port `3478` plus 2 passive TCP host candidates on port `443` (`tcptype passive`).
   - HTTP signaling validates `transport` only and forwards `session` asynchronously to the backend app server.
5. **Live WebRTC + `SkydiveEvents/1` handshake over SOCKS5 UDP (`aiortc`, pre-negotiated DC `id=0`, `label=""`):**
   - Full ICE, DTLS, SCTP, and data-channel open completed in ~1.6 s (~141 ms ICE RTT).
   - Omitting `transport.dcid: 0` resulted in an SCTP User-Initiated Abort (cause `12`) with no stream-0 message; including `dcid: 0` without `session.computer.timing.client_action_freshness` returned an asynchronous stream-0 JSON error (`code: "client_upgrade_required"`, `param: "session.computer.timing.client_action_freshness"`) before aborting.
   - Sending `session.type = "skydive"`, `session.computer.platform = "macos"`, `session.computer.reasoning_effort = "high"`, and `session.computer.timing` (`sleep_mode: "relative"`, `client_monotonic: true`, `client_action_freshness: true`) returned **`session.created`** on SCTP stream `0` and held the session open:
     ```json
     {
       "event_id": "event_...",
       "type": "session.created",
       "session": {
         "id": "rtc_<session_id>",
         "computer": {
           "platform": "macos",
           "keyboard": {
             "layout": "en-US",
             "keys": ["backspace", "cmd", "ctrl", "delete", "down", "end", "enter", "escape", "fn", "home", "left", "option", "pagedown", "pageup", "right", "shift", "space", "tab", "up"],
             "symbolic_hotkeys": ["spotlight"]
           },
           "drawing": {
             "style_profile": "original",
             "supported": ["box", "clear", "fill", "label", "line", "rect"],
             "colors": ["black", "blue", "cyan", "gray", "green", "orange", "primary", "purple", "red", "secondary", "white", "yellow"]
           },
           "timing": {
             "sleep_mode": "relative"
           },
           "reasoning_effort": "high",
           "previews": [],
           "capabilities": ["pointer", "keyboard", "drawing", "timing"]
         },
         "tools": []
       }
     }
     ```
6. **Closed-loop vision, input, `platform: "windows"`, and custom `session.tools` over SOCKS5 UDP (`scripts/probe_webrtc.py`):**
   - Streaming single-slice, no-SEI H.264 video (`1280x720`, `PACKET_MAX = 1050` for WireGuard MTU `1280`, zero RTP loss) plus `input.text.append` (`event_id` mandatory) produced `input.accepted` in ~145 ms and pixel-exact `computer.move`, `computer.click`, `computer.text`, and `computer.hold`/`computer.press`/`computer.release` batches within ~380-700 ms.
   - `platform: "linux"` is rejected (`Supported values are macos, windows.`); `platform: "windows"` enables standard PC modifiers (`ctrl`, `alt`, `win`), custom function keys (`f1`..`f12`), and `symbolic_hotkeys: []`.
   - Custom function tools passed in `session.tools` are accepted, echoed in `session.created`, invoked via `tool.call`, and resumed seamlessly after `tool.result.submit` -> `input.accepted`.
   - **Live voice input & audio direction:** Streaming 48 kHz Opus speech (no DataChannel text at all) triggers live desktop actions (including mid-sentence overlap, e.g. `computer.text "banana"` arriving ~60 ms before the sentence finished, 0% RTP loss and ~0.6 ms jitter concurrently with H.264 video + SCTP in stock `aiortc`). Skydive has **no** return audio output (0 inbound audio RTP packets across 37 sessions; macOS binary has no audio playout stubs). Note: some router hardware NAT offload implementations drop sustained LAN->WireGuard UDP flows above ~30 pps after ~0.7-1.0 s (requiring hardware NAT offload disabled or TCP encapsulation to the US exit proxy for 50 pps audio / >30 pkt/s video).
   - **Live drawing, previews, inspect, and safety:** Live-captured `box`, `line`, `arc`, `platter`, `label`, `sleep`, `scroll` (`dy < 0` down), `drag` (press-at-cursor + moves + release), `inspect`/`inspect.started`, streaming `op: begin|delta|ready` previews, `computer.safety.started`/`finished`, and interactive `computer.confirm`. Drawing and confirm coordinates use `[x, y]` arrays (not `{x, y}` objects); `drawing.style_profile` accepts only `"original"` and `"ink"`; `drawing.supported: []` falls back to default drawing rather than disabling it.
   - **Model slugs, Statsig configs & H.264 SEI:** `session.model` is the only model field (no speed-tier wire field exists; explicit Codex/Terra slugs return `model_not_found` on this account). Live Statsig `POST https://ab.chatgpt.com/v1/initialize` (via US exit proxy, using the public client SDK key embedded in the macOS binary) returned all 10 Skydive dynamic configs (`skydive-fps-cap = {"fps": 30}`, `skydive-guardian = {"mode": "confession", "thresholds": {"guardian_external:deny": 0.2308}}`, `skydive-instant-typing = true`), with `skydive-models` evaluating to `{}` (`passed: false`) on the tested account. Properly framed `user_data_unregistered` SEI with `0x03` emulation-prevention bytes decodes cleanly while malformed SEI silently breaks decode; the release macOS binary emits no SEI and server timing is RTCP-derived.
   - Full wire schemas, all 33 commands, 32x32 patch budgets, bitrate formula, timing defaults, and Linux/Hyprland implementation mapping are documented in [`LINUX_HARNESS_SPEC.md`](./LINUX_HARNESS_SPEC.md).

---

## Key Virtual Addresses (`Skydive` `26.1213.1002518`)

| VA Range | Purpose |
|---|---|
| `0x10000f800..0x100011600` | `codex app-server` launch, `initialize`, `getAuthStatus`, `configRequirements/read` |
| `0x100016000..0x100016400` | `GET /backend-api/wham/usage` request builder |
| `0x10003e800..0x100040000` | Keychain (`SecItem*`) usage for `SkydiveHelper` enrollment |
| `0x10029ee00..0x10029f180` | Shared base `URLRequest` headers (`User-Agent`, `OAI-Client-Version`, `Authorization`, `ChatGPT-Account-ID`) |
| `0x10029f400..0x10029fc60` | `GET /backend-api/tbo/primary` lookup (`X-OpenAI-Product-Sku: aeon`) |
| `0x100b73b00..0x100b74b00` | `https+skydive-v1://chatgpt.com/realtime/sd` scheme & unused `X-Skydive-Preview` constant |
| `0x100b89540..0x100b8c500` | `/realtime/sd` offer headers (`SkydiveEvents/1`) and `{"session":...,"transport":...}` JSON assembly (`computer`, `timing`, `dcid`) |
| `0x100bb7480..0x100bb8100` | `CallSdpExchangeClient` POST, `"forbidden"` error check, `OpenAI-Cache-Expires-At` parsing |
| `0x100bd5cc0..0x100bd5d20` | Pre-negotiated `LKRTCDataChannelConfiguration` (`isNegotiated = true`, `channelId = 0`, label `""`) |

---

## Project Layout & Scripts

```text
.
├── README.md
├── LINUX_HARNESS_SPEC.md      # Complete 1-to-1 Linux replication spec (wire protocol, media, timing, Hyprland mapping)
├── binaries/                  # Not included in repo; fetch locally via scripts/fetch_skydive.py
└── scripts/
    ├── fetch_skydive.py       # Fetch latest appcast and range-extract binaries from OpenAI's zip
    ├── inspect_binary.py      # Mach-O section, cstring, xref, URLRequest, and Swift small-string analyzer
    ├── inspect_asar.py        # Search ChatGPT.app's app.asar for Skydive host integration code
    ├── probe_webrtc.py        # Live WebRTC + SkydiveEvents/1 probe (direct or via HTTP/SOCKS5 proxy)
    ├── skydive_hypr.py        # Live Hyprland voice-control POC (uses bundled ../hypr-cua-mcp)
    └── toast_overlay.py       # Click-through GTK3 Wayland layer-shell status pill
```

### Usage Examples

```bash
# Build the bundled Wayland input daemon once, then run the Hyprland voice POC
make -C ../hypr-cua-mcp/native
export SKYDIVE_TOKEN="<chatgpt-oauth-access-token>"
export SKYDIVE_ACCOUNT_ID="<chatgpt-account-id>"
uv run scripts/skydive_hypr.py --no-proxy --fps 15
# (Or omit --no-proxy and pass --proxy-host / --proxy-port to route through an HTTP + SOCKS5 UDP proxy)

# Run a live closed-loop WebRTC + H.264 vision + action probe via a US HTTP/SOCKS5 proxy
uv run scripts/probe_webrtc.py --proxy-host 127.0.0.1 --proxy-port 1080 --platform windows \
  --prompt "Click the red button on screen, then type the 4-digit code shown inside it." \
  --auto-ack --duration 12

# List endpoints in the Skydive binary
python3 scripts/inspect_binary.py endpoints

# Find all URLRequest header/method/cookie call sites
python3 scripts/inspect_binary.py http-calls

# Decode cstrings and Swift inline small strings in an address range
python3 scripts/inspect_binary.py decode 0x10029ee00 0x10029fc60

# Find ADRP+ADD xrefs to matching cstrings
python3 scripts/inspect_binary.py xrefs "realtime/sd|tbo/primary|chatgptAuthTokens"

# Inspect Swift reflection field names around a struct field
python3 scripts/inspect_binary.py refl "transport"

# Search ChatGPT.app's app.asar for Skydive launcher/settings code
python3 scripts/inspect_asar.py "codex-app-skydive|settings\.sock"

# Fetch a build locally from OpenAI's Sparkle appcast (add --list to only list entries)
python3 scripts/fetch_skydive.py
```

---

## Open Questions

- Concrete `session.model` slug values for Default vs. Pro 500 `Fastest` (delivered via Statsig `skydive-models`, currently gated `passed: false` on tested account).
- Server-side gating of `telemetry.frame` (accepted in `session` as `frame_telemetry: true` but emits 0 events on tested account) and live trigger for `computer.label.updated`.
- Exact structured accessibility payload schema expected by `computer.inspect` results (plain-string `output` is rejected; empty `{command_id, status, timestamp}` ack is accepted).

## Sources

- [Meet Skydive | OpenAI](https://openai.com/index/meet-skydive/)
- [Addendum to GPT-6 Astra System Card: GPT-6.1 Terra](https://deploymentsafety.openai.com/gpt-6-1-terra/introducing-skydive)
- [Using Skydive on your Mac | OpenAI Help Center](https://help.openai.com/en/articles/20001745-using-skydive-on-your-mac)
- [AY Automate - OpenAI Skydive Explained](https://www.ayautomate.com/blog/openai-skydive)
