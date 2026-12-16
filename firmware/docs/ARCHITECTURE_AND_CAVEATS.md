# Jarvis Arc - Engineering Findings & Hardware Caveats

Field notes, measured constraints, and hard-won pitfalls from bringing up the **Waveshare ESP32-S3-Touch-LCD-1.85B** firmware (`jarvis-arc`) with full-duplex Jarvis Voice, Windows Overtake Procedure, BLE hotspot keepalive, wireless OTA, and warm-WSS Connected Standby.

## 1. Waveshare 1.85B Hardware (Rev 1.1)

- **Buttons (`BOOT` vs `PWR`):** Only the large `BOOT` button (`GPIO0`, active-low) is readable by software. The small `PWR` button opposite USB-C drives the `ECJ23001` hardware power latch (hold ~2 s off, ~1 s on); `VBUS` holds `PWR_N_EN` high whenever USB-C is plugged in, and unplugging USB-C does not power-cycle the board while a battery is connected.
- **Battery fuel gauge (`BQ27220` @ `0x55`, 500 mAh):** On Rev 1.1, `BIN` is tied to GND and the `ETA6098` charger floats `VBAT` to ~4.2 V on USB power. A `100%` / `4.2 V` reading on USB does not prove a battery is attached; verify real battery presence via discharge current (`batt_ma`) or unplug behavior.
- **Shared `I2C_NUM_1` (`SDA=GPIO11`, `SCL=GPIO10`, 400 kHz):** Hosts CST816S touch (`0x15`, `RST=GPIO1`, `INT=GPIO4`), ES8311 DAC (`0x18`), ES7210 ADC (`0x40`), PCF85063A RTC (`0x51`), BQ27220 gauge (`0x55`), and QMI8658 IMU (`0x6B`).
- **Audio (`I2S_NUM_1`, `PA=GPIO9`):** ES8311 + ES7210 run full-duplex 16 kHz with ES7210 in 4-slot TDM (`REF=slot 0`, `MIC1=slot 1`, `MIC2=slot 3`) for hardware AEC reference.
- **Display (`ST77916` QSPI 360x360):** `CS=GPIO21`, `SCLK=GPIO40`, `D0..D3=GPIO46/45/42/41`, `RST=GPIO3`, `BL=GPIO5`. `bsp_display_show()` must be called after LVGL renders the initial frame to release the boot backlight hold.

## 2. Build, Provisioning & Wireless Diagnostics

- **Environment:** Source your ESP-IDF environment (`export.sh`) before running `idf.py` or `tools/provision.py`.
- **`sdkconfig.defaults` override trap:** Editing `sdkconfig.defaults` has no effect if `sdkconfig` already exists. Always run `rm -f sdkconfig && idf.py build` after changing `sdkconfig.defaults`, and verify the resulting symbols in `sdkconfig`.
- **USB flashing quirks:**
  - On Linux, `/dev/ttyACM0` is `root:uucp` (`0660`); grant user access via `sudo setfacl -m u:$USER:rw /dev/ttyACM0` before running `tools/provision.py`.
  - Marginal USB-C cables fail mid-flash with `EOVERFLOW` (`-75`) / `ENODATA` (`-61`); `tools/provision.py` flashes everything in one single-session `write_flash --before usb_reset` call (`--erase` adds `--erase-all`).
  - After flashing in ROM download mode entered via physical `BOOT`, `esptool`'s RTS reset keeps the ESP32-S3 in ROM download mode - perform a physical `PWR` cycle (2 s off, 1 s on) to boot the app.
  - Multiline TLS PEM certificates break inline NVS CSV; `tools/provision.py` writes a mode-600 temp PEM file and references it via `voice_cert_pem,file,string,<path>`.
- **WireGuard OTA & live diagnostics (`<wg_ip>:8080`, `X-Arc-Token` required, peer-locked to `control_host`):**
  - `GET /health` - partition, uptime, RSSI, BLE link params, Voice/Overtake state, WireGuard TX counters, lwIP stats, free/min internal SRAM & PSRAM, largest free internal block (`largest_free_int_b`), internal DMA-capable heap (`free_dma_b`, `min_dma_b`, `largest_dma_b`), failed heap allocations since boot (`alloc_fail_cnt`, plus `alloc_fail_size` / `alloc_fail_caps` of the last failure when non-zero; captured lock-free by a `heap_caps_register_failed_alloc_callback()` hook), task stack high-water marks (`stack_hwm`; `arc_ws` is recorded by the WS handler on connect/finish and kept after the session ends, since `xTaskGetHandle()` would race its deletion), battery (`batt_mv`, `batt_ma`, `batt_pct`, `batt_age_s` = seconds since the last good BQ27220 read, `-1` before the first), USB link (`usb_mounted`, `usb_suspended`, `usb_ready`, `usb_soft_off`), `pm_usb_hold` (`arc_usb_apb` held), `auto_sleep_inhibited` (USB/charger power detected, see Section 4), `standby`, `voice_warm`, `busy`. `overtake_stage` reads `no_usb` when no USB host is ready (unplugged, PC suspended, or soft-disconnected) and `standby` when USB is ready but the coordinator is not listening on `:50101`.
  - `GET /logs` - 16 KB PSRAM ring buffer of live `ESP_LOG*` output (essential since `CONFIG_ESP_CONSOLE_NONE=y` frees native USB for TinyUSB).
  - `GET /logs?pm=1` - streams full `esp_pm_dump_locks()` + `esp_timer_dump()` directly via `open_memstream()` (bypassing the 192-byte log-ring line truncation).
  - `GET /logs?wifi=1` - triggers `esp_wifi_statis_dump(WIFI_STATIS_BUFFER | WIFI_STATIS_RXTX)` into the log ring.
  - `POST /standby` / `POST /standby?wake=1[&voice=1]` - remote standby/wake control.
  - `POST /overtake` - opens a 90 s overtake procedure USB window (`{"action":"overtake_usb","window_s":90}`) without waking the screen: USB stays attached and `arc_usb_apb` stays held in standby, and a link that is not ready gets one 60 ms detach/attach pulse.
  - `POST /ota` - verified by `X-Arc-Sha256`, auto-wakes from standby and cleanly closes warm-standby WSS before flashing; the new image cancels bootloader rollback (`arc_ota_confirm_running_app()`) only after Wi-Fi, WireGuard, and the OTA HTTP server come up cleanly; otherwise the next reset boots the previous slot, and `tools/ota.py` fails when the badge returns on its old partition.

## 3. Internal SRAM & PSRAM Discipline

Internal SRAM is the tightest resource on this board (~57 KB free internal / ~51 KB DMA at idle with I2S DMA pre-allocated and 32 KB D-cache, dropping to ~42 KB internal / ~35 KB DMA during active Voice; was ~25 KB idle / ~7 KB min internal - ~0 KB DMA after subtracting the 8 KB non-DMA RTC FAST heap - at 64 KB D-cache):

- **Pre-allocate I2S DMA at boot (`esp32_s3_touch_lcd_1_85B.cpp`):** `bsp_audio_init_channels()` initializes I2S TX/RX directly to `16 kHz / 32-bit / STEREO` (`23 KB` total across 6x240-frame TX+RX rings) before Wi-Fi/BLE/LVGL fragment internal SRAM. Leaving boot init at 16-bit mono (5.8 KB) caused RX DMA reallocation on `audio_open` to fail OOM after `CONFIG_PM_ENABLE` took ~4 KB; `esp_codec_dev_open()` ignores `data_if->set_fmt()` errors and still calls `i2s_channel_enable()`, triggering a NULL dereference panic at `gdma_start(handle->dma.desc[0])`.
- **SRAM budget settings (`sdkconfig.defaults` + `arc_ui.cpp`):**
  - `CONFIG_ESP32S3_DATA_CACHE_32KB=y` (was 64 KB): returns the 32 KiB DMA-capable internal DRAM block at `0x3FCF0000` to the heap, as headroom for Wi-Fi, the per-operation internal DMA allocations of hardware AES (`CONFIG_MBEDTLS_HARDWARE_AES` stays on), and the voice WSS. Watch `min_dma_b`, `largest_dma_b`, and `alloc_fail_cnt` in `/health`.
  - `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=0` and `CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL=65536`
  - `CONFIG_ESP_WIFI_IRAM_OPT=n` and `CONFIG_ESP_WIFI_RX_IRAM_OPT=n`
  - `CONFIG_ESP_WIFI_STATIC_TX_BUFFER_NUM=8`, `CONFIG_ESP_WIFI_TX_BA_WIN=8`, `CONFIG_ESP_WIFI_STATIC_RX_BUFFER_NUM=6`
  - `CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL=y`
  - `cfg.lv_adapter_cfg.stack_in_psram = true` (+8 KB internal SRAM)
  - PSRAM task stacks (`xTaskCreatePinnedToCoreWithCaps`) for `arc_voice` (12 KB), `arc_overtake` (8 KB), and `arc_audio` tasks (8 KB each; must exit via `vTaskDeleteWithCaps(NULL)`). `arc_ws` (`esp_websocket_client`, 12 KB) allocates its stack in internal SRAM.
  - Do not enable `CONFIG_ESP_PHY_MAC_BB_PD=y` (~5.3 KB internal SRAM) without freeing equivalent internal SRAM first.
- **PSRAM stack safety:** Tasks running on PSRAM stacks must never write NVS or SPI flash (`cache_utils.c` asserts). Keep NVS writes (`save_user_prefs`) and OTA flash writes inside `telemetry_task` / `httpd` (internal stacks).
- **`telemetry_task` stack safety:** `telemetry_task` has a 4 KB internal stack; never call `lv_refr_now()` on it. `arc_ui_exit_standby()` resumes the LVGL adapter and signals `arc_action_request_screen_wake()` so LVGL's 8 KB task executes `wake_screen()`.
- **Task priority hierarchy:** Keep UI/background strictly below real-time audio and WS I/O:
  - `arc_ws`, `arc_aud_play`, `arc_aud_in`: **6**
  - `arc_voice`, `arc_aud_out`, `arc_network`: **5**
  - `lvgl`, `arc_overtake`, `arc_ota` (`httpd`): **4**
  - `arc_telemetry`: **3**

## 4. Connected Standby, Light Sleep & Power Gotchas

Power draw on the 500 mAh LiPo cell (BQ27220 readings):
- Active Voice call: `-290 mA` (~1.7 h)
- Awake idle (screen on): `-237` to `-271 mA` (~2 h)
- Cold Connected Standby (WSS closed, Wi-Fi + WG + BLE up): `-18 mA` (~27 h)
- Warm-WSS Connected Standby (WSS + server workers warm, upstream voice model `$0/hr` sleeping): `-22 mA` (~78% hardware Light Sleep, ~22 h)

Critical Light Sleep pitfalls resolved in firmware:

- **BLE without an external 32 kHz crystal:** `CONFIG_BT_CTRL_LPCLK_SEL_MAIN_XTAL=y` alone causes `BLE_INIT` to acquire a permanent `btLS` (`ESP_PM_NO_LIGHT_SLEEP`) lock, locking `light_sleep_counts` at `0` (`-74 mA` standby). Adding `CONFIG_BT_CTRL_MAIN_XTAL_PU_DURING_LIGHT_SLEEP=y` keeps the 40 MHz XTAL powered in Light Sleep, eliminating `btLS` while maintaining crystal-accurate BLE timing for Samsung Hotspot keepalive.
- **Light Sleep GPIO isolation (`CONFIG_PM_SLP_DISABLE_GPIO=y`):** Automatically forced on ESP32-S3 by `CONFIG_ESP_SLEEP_GPIO_RESET_WORKAROUND=y`, switching all GPIOs to `GPIO_MODE_DISABLE` + `GPIO_FLOATING` on every Light Sleep entry. This floated active-low `BSP_LCD_RST` (GPIO3) and `BSP_TOUCH_RST` (GPIO1) low, hardware-resetting the ST77916 panel (all-white screen on wake) and CST816S touch (`I2C read failed`). Call `gpio_sleep_sel_dis()` on `BSP_LCD_RST`, `BSP_LCD_CS`, `BSP_LCD_BACKLIGHT`, `BSP_TOUCH_RST`, and `BSP_AUDIO_PA`. (`gpio_wakeup_enable()` calls `gpio_hal_sleep_sel_dis()` automatically for `GPIO0`.)
- **LEDC backlight freeze (lit-but-black screen):** `ledc_update_duty(0)` latches only at the next 5 kHz PWM period overflow (up to 200 us). Calling `ledc_timer_pause()` immediately afterward freezes `GPIO5` HIGH whenever it lands in the ON phase of the PWM cycle (~81 mA backlight on while ST77916 is in `SLPIN`). Always call `ledc_stop(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_1, 0)` before `ledc_timer_pause()`.
- **Eliminating periodic Light Sleep wakeups:**
  - `esp_lv_adapter` creates a 2 ms periodic `LVGL tick` `esp_timer` that `esp_lv_adapter_pause()` does not stop. Configure `tick_period_ms = 60000` and register `lv_tick_set_cb(arc_lv_tick_ms)` (`esp_timer_get_time() / 1000`).
  - `iot_button` polls `GPIO0` every 5 ms unless `gpio_cfg.enable_power_save = true` is set (uses interrupt + Light Sleep GPIO wakeup).
  - Leave I2S TX/RX channels disabled after `bsp_audio_init_channels()` so `i2s_driver` PM locks stay at `0` until `esp_codec_dev_open()` runs (and `esp_codec_dev_close()` disables both duplex channels cleanly).
  - Idle `voice_task`, `overtake` (`control_task`), and `network_task` block on task notifications / event groups; `overtake.c` gates `:50101` dialing on `arc_usb_ready()`. USB attach never wakes the screen.
  - Wi-Fi uses `WIFI_PS_MAX_MODEM` with `.listen_interval = 10` (~1.024 s beacon interval) in standby and switches back to `WIFI_PS_NONE` on wake.

USB in Connected Standby vs hardware Light Sleep:

- **Two separate states:** Connected Standby (screen off, Voice paused, Wi-Fi modem sleep) is a UI/radio state. Hardware Light Sleep (BBPLL off, `-18` to `-22 mA` on battery) only happens when no PM lock blocks it. Light Sleep calls `rtc_clk_bbpll_disable()`, which stops the 48 MHz USB clock; plugged into Windows, that made Windows reset and re-enumerate the port (an attach-wake bounce loop), and repeated resets wedged USB until reboot.
- **No VBUS sense:** The 1.85B has no VBUS GPIO (`vbus_monitor_io = -1`, `bvalid` tied high), so `TINYUSB_EVENT_DETACHED` never fires on unplug; only `TINYUSB_EVENT_SUSPENDED` does (~3 ms after SOFs stop). Battery current is the only unplug signal.
- **One owner:** `telemetry_task` (under `s_power_lock`) runs `sync_usb_power_policy_locked()` on every loop, on standby entry/exit, and immediately on every TinyUSB attach/detach/suspend/resume event (callbacks only notify; they never touch PM locks). In standby it holds the non-recursive `arc_usb_apb` lock (`ESP_PM_APB_FREQ_MAX`: 80 MHz, BBPLL and USB clock alive, no Light Sleep) while USB is ready, a `POST /overtake` window is open, or battery discharge is unconfirmed. Discharge counts as confirmed after 3 consecutive good BQ27220 reads below `-10 mA` (`3 s` standby poll, so ~6-9 s after unplug); a failed read never counts as a sample. Once confirmed, it soft-disconnects USB first (`tud_disconnect()`, so a host sees a clean unplug) and then releases the lock. A plug-in shows up as charge current on the next poll, which takes the lock first and then reconnects.
- **Handoff order:** Standby entry runs the policy before releasing `arc_awake_cpu`/`arc_awake_ls`, so USB never sees a Light Sleep gap; wake re-takes the awake locks before releasing `arc_usb_apb`.
- **Do not enable `CONFIG_TINYUSB_PM`:** its `NO_LIGHT_SLEEP` lock blocks battery Light Sleep from boot and, without VBUS sense, is never released on unplug. `CONFIG_TINYUSB_SUSPEND_CALLBACK` / `CONFIG_TINYUSB_RESUME_CALLBACK` are enabled only to deliver events.
- **Consequence:** If the BQ27220 never produces a good read, standby keeps `arc_usb_apb` held and never reaches hardware Light Sleep (fail-safe for USB, costly on battery). `batt_age_s` in `/health` shows this.
- **No automatic sleep on USB / external power (`arc_power_auto_sleep_inhibited()`):** True while USB is ready, or for 10 s after the last good gauge read at `>= -10 mA` (>3x the 2 s awake / 3 s standby polls, so stale evidence expires if I2C stalls); cleared as soon as discharge is confirmed. While true, the HUD never auto-dims or auto-sleeps, and Voice auto-pause (idle or server eco sleep) still pauses the session into warm WSS but does not request device standby; the HUD then shows `PAUSED` / `Tap VOICE or press BOOT`. Manual standby (`BOOT` long-press, HUD `SLEEP`, `POST /standby`) is unchanged and still enters Connected Standby holding `arc_usb_apb`. While auto-sleep is suppressed (busy Voice/Overtake/OTA or USB), `ui_tick()` keeps LVGL inactivity at zero, so a session end or unplug gets a full `auto_sleep_sec` countdown instead of an instant standby.
- **Unplug during an overtake procedure:** `overtake.c` / `usb_overtake.c` check `arc_usb_mounted()`, which deliberately tolerates a host suspend, and without VBUS sense an unplug looks like a suspend. `telemetry_task` therefore calls `arc_action_request_overtake_abort()` (once per procedure) when USB is not ready and battery discharge is confirmed.

## 5. Warm-WSS Standby Protocol (`/phone/v1`)

- **Why warm-WSS:** Closing WSS on standby forced a ~4.7 s cold wake (`1.51 s` badge TLS/WS handshake + `3.28 s` voice backend startup spinning up diarizer, assistant workers, and cold model session). Keeping WSS open costs ~4 mA extra (`-22 mA` vs `-18 mA`) and cuts wake to **`1.03 s`** (`168 ms` local codec + AFE open, `846 ms` server session resume); the server buffers incoming audio while waking, so speech is captured immediately after pressing `BOOT`.
- **Wire messages:**
  - Badge -> server: `{"type":"standby","active":true}` before calling `arc_audio_stop()`; `{"type":"standby","active":false}` immediately on wake (sent before `arc_audio_start()` so the voice session resumes in parallel with local audio init).
  - Server-side behavior: suppresses the 2 s capture/playback stall watchdog while standby is active (keeping the 10 s heartbeat / 30 s idle timeout active), pauses the upstream voice model socket while keeping local workers warm, and wakes on resume.
- **Desktop-stop / backend-switch caveat:** Stopping the session from desktop (or switching to PC audio) releases the badge lease and sends `configure(cap=0, play=0)` to the sleeping badge. The server must keep standby state intact across `configured` and re-acquire listeners if `standby: false` arrives with no active lease; the badge also sends `{"type":"start_listening"}` when resuming from a `cap=0, play=0` epoch.
- **Single-source-of-truth state:** `arc_voice_is_live(&s)` returns `false` when `s->voice_paused` is set, so HUD auto-sleep, UI view routing, `BOOT` button wake/resume (preserving short-press = MUTE/UNMUTE during active calls), and `/health` `busy: false` for OTA all stay consistent automatically.

## 6. Voice Audio, Networking, BLE & Overtake Procedure Caveats

- **ESP-SR AFE (`arc_audio.c`):** Use `AFE_TYPE_FD` + `AEC_MODE_SR_LOW_COST` + `ns_init = false` for 2-mic + ref (`"MMR"`). `AFE_TYPE_VC` forces single-mic and panics in `esp-sr` 2.4.7. Set `fetch_with_delay` to `200 ms` (>3x the 64 ms feed chunk) to avoid empty-ringbuffer log spam.
- **Full-duplex WS/lwIP deadlock & write timeouts:**
  - Enable `CONFIG_ESP_WS_CLIENT_SEPARATE_TX_LOCK=y` and `CONFIG_MBEDTLS_SSL_RENEGOTIATION=n` so `voice_task` TX cannot deadlock against `arc_ws` RX reads.
  - Set `CONFIG_LWIP_TCP_MSS=1200` (matching 1280-byte WireGuard MTU), `CONFIG_LWIP_TCP_RECVMBOX_SIZE=64`, `CONFIG_LWIP_TCPIP_RECVMBOX_SIZE=64`, `CONFIG_LWIP_TCP_SND_BUF_DEFAULT=57600`, `CONFIG_LWIP_TCP_WND_DEFAULT=57600` (`TCP_SNDLOWAT = SND_BUF / 2 = 28.8 KB` stays above a full 16-frame capture window `~23 KB` so `select(writeset)` never blocks mid-window and causes `TCP err=0 tls=0` write timeouts), `CONFIG_LWIP_TCP_SACK_OUT=y`, `CONFIG_LWIP_TCP_TMR_INTERVAL=100`, `CONFIG_LWIP_TCP_RTO_TIME=600`, `WS_SEND_TIMEOUT_MS=3500`, and `WS_PING_INTERVAL_SEC=3600` (app-level JSON ping/pong runs every 10 s).
- **Android hotspot Wi-Fi-sharing uplink drops:** On-device `esp_wireguard_get_tx_stats()` + `esp_wifi_statis_dump` confirmed zero ESP32-S3 TX drops (`wg_tx_err=0`, `lwip_link_drop=0`, `fail_oom=0`, LMAC retries `0`) even when phone hotspot Wi-Fi-sharing experienced burst uplink drops downstream; SACK + 600 ms RTO recovers single drops inside the server's 2 s audio stall window.
- **Fast WireGuard bring-up:** `CONFIG_LWIP_SNTP_STARTUP_DELAY=n` + direct UDP/123 SNTP query to `162.159.200.1` avoids lwIP's random 0-5 s SNTP startup delay and prevents 1970 TAI64N handshakes from being dropped by the WireGuard peer, reaching WG UP + OTA ready in ~3-5 s.
- **BLE Hotspot wake-beacon (`arc_ble.c`):**
  - Use a Consumer-Control-only HID report descriptor (no Keyboard/Mouse usages) so Android does not hide the soft keyboard.
  - `CONFIG_BT_NIMBLE_HID_SERVICE=y` is required (defaults `n`), and `CONFIG_BT_NIMBLE_SPS_SERVICE=y` must remain enabled (`nimble_hidd.c` requires it unconditionally).
  - Parking BLE at 500-750 ms / latency 4 / 10 s supervision timeout after Wi-Fi connects keeps Samsung Modes & Routines Mobile Hotspot alive without fighting 2.4 GHz Voice, and turns Hotspot off ~10 s after power-off. Known minor quirk: a warm OTA reboot while Hotspot is already on bounces Hotspot once at ~10 s before re-linking via BLE at ~21 s.
- **Windows Overtake Procedure & WireGuard firewall:**
  - Never pass C `U`-suffixed integer macros through `ARC_STRINGIFY` into PowerShell (causes parser syntax errors on stage-2 loader).
  - `overtake.c` peeks (`MSG_PEEK | MSG_DONTWAIT`) before logging `Windows overtake procedure paired` so a half-closed `FIN` during helper staging does not flash-enter and exit the overtake procedure in 1 ms.
  - Your WireGuard hub firewall must allow `<badge_wg_ip> -> <control_host>` on `tcp/50101` (Overtake Procedure) and your voice bridge port (e.g. `tcp/8443`), and `<control_host> -> <badge_wg_ip>` on `tcp/8080` (OTA/diagnostics).

## 7. Host-Safe VM Overtake Testing Tip

Never arm `:50101` while `303a:4011` is attached to your Linux desktop host with `usbhid` bound: the badge will type `ESC` + `Win+R` + the PowerShell bootstrap directly into your active desktop session. When testing against a local QEMU/libvirt Windows VM, unbind `usbhid` (binding only the generic `usb` driver with `drivers_autoprobe=0`) before passing `0x303a:0x4011` through to the guest, and always stop the `:50101` coordinator before detaching the device back to the host.
