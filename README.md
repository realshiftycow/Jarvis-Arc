# Jarvis Arc Firmware & OpenAI Skydive Research

This repo has the ESP32-S3 badge firmware, the Windows PowerShell helper and the OpenAI Skydive reverse-engineering notes + WebRTC scripts from the demo. Treat it as reference code and protocol research rather than a plug-and-play install - my personal home-server voice backend and the host-side `:50101` overtake coordinator aren't included here.

## What's inside

- [`firmware/`](firmware/) - ESP-IDF firmware for the Waveshare ESP32-S3-Touch-LCD-1.85B (TinyUSB HID + CDC serial overtake bootstrap, BLE hotspot wake trigger for Samsung Modes & Routines, WireGuard, full-duplex WSS voice with ESP-SR AEC, Light Sleep, OTA and the round display UI), the embedded Windows helper (`firmware/windows/overtake_helper.ps1`) and hardware/SRAM notes in [`firmware/docs/ARCHITECTURE_AND_CAVEATS.md`](firmware/docs/ARCHITECTURE_AND_CAVEATS.md).
- [`skydive-research/`](skydive-research/) - OpenAI Skydive protocol notes ([`README.md`](skydive-research/README.md)), full 33-command wire spec ([`LINUX_HARNESS_SPEC.md`](skydive-research/LINUX_HARNESS_SPEC.md)) and scripts for fetching/inspecting the macOS binary, probing Skydive over WebRTC (`platform: "windows"` + SOCKS5 UDP) and a rough Hyprland voice POC.

## Notes before you run anything

- **Use only on machines you own or have permission to control.** When armed by its coordinator, the badge types `Win+R` over USB HID and transfers `overtake_helper.ps1`, which can capture the screen, inject mouse/keyboard input and run PowerShell commands as the signed-in user. The helper always stays in a visible console window and stops immediately if you unplug USB or hit `Ctrl+C`. Don't arm the coordinator while the badge is plugged into your own dev machine unless USB HID is isolated to a VM.
- **No secrets or OpenAI binaries are included.** For the badge, copy `firmware/secrets/provisioning.example.json` to `firmware/secrets/provisioning.json` (`chmod 600`) and fill in your own Wi-Fi/WireGuard/host config. For Skydive binary analysis, run `python3 skydive-research/scripts/fetch_skydive.py` to pull the files locally into the gitignored `skydive-research/binaries/` directory.
- **Hyprland POC (`skydive-research/scripts/skydive_hypr.py`):** this is an experimental reference script (mic is on by default, no confirmation UI yet, temporarily toggles colliding Hyprland binds) and imports an external Wayland input/IPC module (`hypr_cua` via `HYPR_CUA_SRC`). You'll need to swap those calls for `ydotool`/`wtype`/`hyprctl` or your own daemon if you want to run it.

## License

Original code and research notes are under the [MIT License](LICENSE). Vendored ESP-IDF components in `firmware/components/` keep their own upstream licenses.
