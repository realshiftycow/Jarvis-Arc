# Jarvis Arc

ESP-IDF firmware for the **Waveshare ESP32-S3-Touch-LCD-1.85B** (CNC aluminum round touch badge)
combining a fast-boot Jarvis Windows overtake procedure adapter with full-duplex Jarvis voice (`/phone/v1`)
and a voice-synced Iron Man Arc Reactor 360x360 round UI.

## Capabilities

- **Hardened overtake procedure protocol on ESP32-S3:** Native TinyUSB composite HID keyboard + CDC ACM
  (`303A:4011`) with 3-attempt `ESC` + `Win+R` escalation, DTR-independent `P`/`R` serial readiness
  handshake, 1 KiB chunked helper transfer (`R`/`H`/`C`/`V`/`X` ACKs), SHA-256 verification of the
  canonical `windows/overtake_helper.ps1` (override via `-DJARVIS_OVERTAKE_HELPER=...`), and Windows
  PowerShell `ERR!` forwarding.
- **Full-duplex Jarvis Voice (`/phone/v1`):** Explicit button/touch-triggered WSS bridge over
  WireGuard with pinned leaf TLS certificate verification, 16 kHz mono PCM16 (40 ms frames),
  ES8311 DAC + ES7210 dual-mic + MIC3 hardware DAC reference feeding ESP-SR AFE (`MMR`, `AFE_TYPE_FD`)
  AEC/SE, flow-control windows, barge-in `clear`, mute, and `assistant_status` state tracking.
- **Phase Matrix UI & controls:**
  - **Overtake Procedure HUD:** Crisp instrument bezel with low-CPU orbiting scanner arc and breathing outer
    matrix dots, Wi-Fi RSSI, WireGuard state, USB host status, overtake procedure stage/calls, BQ27220 battery
    telemetry, and translucent glass controls (`VOICE` / `RETRY` / `ABORT` / `VOL` / `SLEEP`).
  - **Pure Full-Screen Phase Matrix Voice mode:** Auto-activates when Voice connects; low-CPU
    PSRAM-backed 30 FPS 11x11 (89-dot) circular micro-LED matrix with direct dirty-cell stamping
    (zero full-screen phosphor blur). Visually distinguishes idle listening (sapphire 3x3 core),
    user speech intake (arctic cyan-white inward `> > • < <` chevron waves driven by 3-band
    post-AEC mic levels), thinking (rotating matrix radar hand), Jarvis speaking (molten Stark gold
    vertical dot columns), and 4-phase Desktop Control (emerald corner brackets + center cross,
    inward capture waves, dual radar processing sweep, outward mint-white ACK wave or crimson `X`
    on error). Tap anywhere to reveal the translucent `VOL` / `SLEEP` / `MUTE` / `END` overlay for 4 s.
  - **Quick Controls & Warm-WSS Connected Standby:** 1-tap `VOL` (speaker volume 0-100%, screen
    brightness 10-100%, auto-sleep timeout `OFF / 30s / 60s / 2m / 5m`, all persisted in NVS),
    `BT PAIR` (NimBLE Consumer-Control HID wake-beacon that auto-reconnects to a bonded Android
    phone when Wi-Fi is offline to trigger Samsung Modes & Routines Mobile Hotspot, then parks BLE
    at a ~500-750 ms / latency-4 interval once Wi-Fi joins so the hotspot stays up until
    power-off), and 1-tap `SLEEP`. Connected Standby puts the ST77916 panel in `SLPIN`, stops LEDC
    backlight cleanly, pauses Voice (`standby: true` - stopping local I2S/AFE and letting the
    server sleep the upstream voice model to `$0/hr` while keeping WSS + local workers warm), switches Wi-Fi to
    `WIFI_PS_MAX_MODEM` (`listen_interval=10`), and enters ESP32-S3 hardware Light Sleep (~22 mA
    warm-WSS / ~18 mA cold standby). Voice auto-pauses on server `eco_sleep`, 15 s quiet after a
    reply, or 30 s quiet with no speech, returning to Connected Standby on battery while staying
    awake on USB/charger power (which also suppresses HUD auto-dim/sleep; manual standby still works).
  - **Physical `BOOT` button:**
    - *From Connected Standby:* short press wakes and resumes/starts Voice (~1 s to listening; local
      mic streaming & server speech buffering active in ~170 ms); double or long press wakes HUD
      only.
    - *Awake during active Voice:* short press toggles **MUTE / UNMUTE**; double press flips
      Telemetry Details; long press (1.5 s) pauses Voice into Connected Standby.
    - *Awake with Voice off/paused:* short press starts/resumes Voice; double press flips Details;
      long press aborts active overtake procedure or enters Connected Standby.

See [docs/ARCHITECTURE_AND_CAVEATS.md](docs/ARCHITECTURE_AND_CAVEATS.md) for Waveshare 1.85B hardware
notes, SRAM budget rules, Light Sleep gotchas, and Voice/Networking troubleshooting details.

## Build & Host Tests

Requires **ESP-IDF 5.5.6** (pinned in `main/idf_component.yml`). `tools/provision.py` uses Linux `/dev/ttyACM*` discovery and `udevadm`.

```sh
# Source your ESP-IDF environment first (e.g. . "$IDF_PATH/export.sh")
cd firmware
idf.py build
cc -Wall -Wextra -Werror -Imain tests/test_protocol.c main/arc_protocol.c -lm -o /tmp/test_arc_protocol && /tmp/test_arc_protocol
python3 -m unittest discover -s tests -v
```

## Authorized Use & Safety

When armed by the provisioned coordinator, the badge uses USB HID (`Win+R`) + CDC serial to launch `windows/overtake_helper.ps1` in a visible console window, granting screen capture, GUI input, and bounded PowerShell execution as the signed-in user. Unplugging the USB cable or pressing `Ctrl+C` ends the session immediately. Only use on machines you own or are authorized to control, and never arm the coordinator while the badge is attached to your own desktop host.

## Provision and Flash

Copy `secrets/provisioning.example.json` to `secrets/provisioning.json` (`chmod 600`), fill in your
own Wi-Fi, WireGuard, controller, and optional voice bridge settings, enter ROM download mode
(`303a:1001`) by holding **BOOT** while powering on or replugging USB-C, then run:

```sh
python3 tools/provision.py \
  --config secrets/provisioning.json \
  --before usb_reset
```

Optional overrides: `--wifi-config <mode-600-wifi.json>` and `--voice-config <mode-600-voice.json>`.
Pass `--app-only` to flash bootloader, `otadata`, and app without touching NVS. Pass `--provision-only`
to rewrite the NVS partition (note: this also clears stored UI preferences and BLE bonds).

## Wireless OTA Updates (Over WireGuard)

Once OTA-capable firmware is flashed, future app updates require no `BOOT` button or USB cable.
The badge runs an HTTP server on TCP port `8080` with application-level filtering restricted to the
provisioned numeric IPv4 `control_host` peer and authenticated with `X-Arc-Token`
(`overtake_token`), verified by `X-Arc-Sha256`, and protected by automatic bootloader rollback. A new
image cancels rollback only after Wi-Fi, WireGuard, and the OTA HTTP server come up cleanly, and
`tools/ota.py` exits non-zero if the badge comes back on its old partition:

```sh
idf.py build && python3 tools/ota.py
```
