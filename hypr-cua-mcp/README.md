# hypr-cua-mcp

Fast, coordinate-accurate Hyprland and Sway (wlroots) computer-use MCP servers and native Wayland input daemon (`hypr-input`).

This directory is both:
1. A standalone **Hyprland / Sway MCP server** (`screenshot`, `zoom`, `act`, `get_state`, `list_windows`, `focus_window`, `hyprctl`/`swaymsg`, `clipboard`) for coding agents and desktop automation.
2. The **Wayland input + IPC backend** used by the live voice-controlled Skydive Hyprland POC in [`../skydive-research/scripts/skydive_hypr.py`](../skydive-research/scripts/skydive_hypr.py).

## Layout

```text
hypr-cua-mcp/
├── native/
│   ├── Makefile
│   ├── hypr-input.c          # Unified C Wayland daemon: zwlr_virtual_pointer_v1 + zwp_virtual_keyboard_v1
│   └── protocols/            # Bundled MIT-licensed Wayland protocol XMLs
├── src/hypr_cua/
│   ├── ipc.py                # Auto-discovery + direct AF_UNIX Hyprland `.socket.sock` IPC
│   ├── sway_ipc.py           # Auto-discovery + direct AF_UNIX Sway i3-ipc (`$SWAYSOCK`) + restart recovery
│   ├── coords.py             # Multi-monitor / HiDPI / transform canonical <-> logical <-> virtual pointer mapping
│   ├── capture.py            # Fast `grim -t ppm` -> Pillow resize/overlay -> WebP/JPEG/PNG
│   ├── clipboard.py          # Deadlock-free `wl-copy` / `wl-paste`
│   ├── input_client.py       # Persistent `hypr-input --daemon` client + fail-fast batch runner
│   ├── schemas.py            # Compact Pydantic action schemas (`anyOf`, explicit field descriptions)
│   ├── server_core.py        # Shared FastMCP runtime owning the 12 compositor-agnostic CUA tools
│   ├── server.py             # Hyprland FastMCP server (`hyprland`: + `focus_window`, `hyprctl`)
│   └── sway_server.py        # Sway FastMCP server (`sway`: + `focus_window`, `swaymsg`)
├── run-mcp.sh                # Hyprland stdio MCP launcher (zero stdout noise)
├── run-sway-mcp.sh           # Sway stdio MCP launcher (zero stdout noise)
└── tests/
```

## Build & Setup

### System prerequisites (Arch Linux / Hyprland / Sway)

- `gcc`, `pkg-config`, `wayland-scanner`, `wayland` (`wayland-client`), `libxkbcommon`
- `grim`, `wl-clipboard` (`wl-copy`, `wl-paste`)
- Python >= 3.10 with `mcp[cli]>=1.10.0,<2`, `pillow>=10`, `pydantic>=2` (either system Python or `.venv`)
- For the Skydive voice POC (`skydive-research/scripts/skydive_hypr.py`): `wf-recorder`, `parec` (PipeWire/PulseAudio), `curl`, `uv` (or Python >= 3.11 with `aiortc`, `pillow`, `numpy`), and optionally GTK3 + `python-gobject` + `python-cairo` + `gtk-layer-shell` (via system `/usr/bin/python3`) for the floating status pill (`--no-toast` to disable).

### 1. Build the native Wayland input driver

```bash
make -C hypr-cua-mcp/native
```

### 2. Optional virtualenv (for running as an MCP server or running tests)

`run-mcp.sh` and `run-sway-mcp.sh` automatically prefer `.venv/bin/python` when present and otherwise fall back to `python3` with `PYTHONPATH="$DIR/src"`.

```bash
(cd hypr-cua-mcp && uv venv --system-site-packages && uv pip install -e ".[dev]")
```

(`--system-site-packages` lets the live GTK3/PyGObject compositor tests find system `gi`; omit it if you only need the MCP server or unit tests.)

### 3. Register as an MCP server

Point your MCP client at `./hypr-cua-mcp/run-mcp.sh` (Hyprland) or `./hypr-cua-mcp/run-sway-mcp.sh` (Sway).

### 4. Run the Skydive Hyprland voice POC

Once `hypr-cua-mcp/native/hypr-input` is built, `skydive_hypr.py` automatically finds the bundled `hypr-cua-mcp/src` package (you can still override it with `HYPR_CUA_SRC`):

```bash
export SKYDIVE_TOKEN="<chatgpt-oauth-access-token>"
export SKYDIVE_ACCOUNT_ID="<chatgpt-account-id>"

# Direct connection (no proxy):
uv run skydive-research/scripts/skydive_hypr.py --no-proxy --fps 15

# Or via an HTTP + SOCKS5 UDP proxy:
uv run skydive-research/scripts/skydive_hypr.py --proxy-host 127.0.0.1 --proxy-port 1080 --fps 15
```

Useful flags: `--output <name>` (target a specific Hyprland monitor; defaults to the focused monitor), `--nvenc` (GPU H.264 passthrough via `wf-recorder`), `--tools` (opt-in Hyprland `list_windows`/`focus_window`/`hyprctl`/`clipboard` function tools), `--keep-binds` (skip suspending colliding Hyprland keybinds), `--no-toast`, `--no-mic`, `--prompt "..."`.

> **Safety & disclaimer:** `skydive_hypr.py` is an unofficial, experimental POC not affiliated with OpenAI; using third-party clients against ChatGPT endpoints may violate OpenAI's terms and any account risk is yours. While running, it streams your captured desktop over WebRTC (and local interface addresses in SDP under `--no-proxy`), captures your microphone by default (`--no-mic` to disable), executes actions without a confirmation UI, and temporarily unbinds colliding Hyprland keybinds (restored on exit or via `hyprctl reload`). Enabling `--tools` additionally gives the remote model raw `hyprctl` (including `dispatch exec`) and clipboard read/write access.

## MCP Tools

| Tool | Purpose | Returns |
| --- | --- | --- |
| `screenshot` | Full desktop or single monitor (`webp`/`jpeg`/`png`, optional `grid` & `mark_x`/`mark_y`) | `[ImageContent, TextContent(json)]` |
| `zoom` | Native-resolution crop of a canonical region (`webp` default, `png` lossless opt-in) | `[ImageContent, TextContent(json)]` |
| `act` | 1-50 action batch (`click`, `double_click`, `triple_click`, `move`, `mouse_down`, `mouse_up`, `drag`, `scroll`, `type`, `keypress`, `key_down`, `key_up`, `hold_key`, `wait`) with fail-fast `RELEASE_ALL` and optional post-action screenshot | `[ImageContent, TextContent(json)]` or `[TextContent(json)]` |
| `get_state` | Fast IPC snapshot: `coord_space`, `monitors`, `active_workspace`, `active_window`, `cursor` | `[TextContent(json)]` |
| `list_windows` | All windows with canonical `rect` (+ `center`) and `logical_rect` | `[TextContent(json)]` |
| `focus_window` | Switches to target window's workspace and focuses it (`address`/`class_regex`/`title_regex`/`pid` on Hyprland; `con_id`/`app_id_regex`/`class_regex`/`title_regex`/`pid` on Sway) | `[TextContent(json)]` |
| `hyprctl` / `swaymsg` | Raw compositor IPC over `.socket.sock` (Hyprland) or `$SWAYSOCK` (Sway) | `[TextContent(json)]` |
| `clipboard` | Wayland clipboard `get`, `set`, or `clear` | `[TextContent(json)]` |
| `click`, `drag`, `scroll`, `type_text`, `keypress`, `wait` | Thin standalone single-action wrappers | `[TextContent(json)]` or `[ImageContent, TextContent(json)]` |

## Environment Variables

- `HYPR_CUA_MAX_DIM` - Default canonical max dimension (default `1920`, `0` = unscaled logical, capped at 8 MP).
- `HYPR_CUA_INPUT_BIN` - Override path to the compiled `hypr-input` binary (defaults to `native/hypr-input`).
- `PYTHON` - Override the Python interpreter used by `run-mcp.sh` / `run-sway-mcp.sh`.
- `HYPRLAND_INSTANCE_SIGNATURE`, `SWAYSOCK`, `WAYLAND_DISPLAY`, `XDG_RUNTIME_DIR` - Auto-discovered from live runtime sockets / `hyprctl instances -j` / `systemctl --user show-environment` when unset; set explicitly to target an isolated session.

## Testing

```bash
(cd hypr-cua-mcp && .venv/bin/pytest -q)
```

Unit tests (`test_core.py`, `test_server.py`, and the non-compositor tests in `test_sway.py`) run anywhere; live compositor tests (`test_native_input.py` and the headless Sway integration test in `test_sway.py`) require `sway`, `grim`, `wl-clipboard`, GTK3 + `python-gobject`, and a compiled `native/hypr-input` binary.

## License

MIT License (see [`../LICENSE`](../LICENSE)). Bundled Wayland protocol XMLs in `native/protocols/` retain their own upstream MIT licenses.
