#!/usr/bin/env python3
# /// script
# requires-python = ">=3.11"
# dependencies = ["aiortc", "pillow", "numpy"]
# ///
"""Voice-controlled Hyprland POC using OpenAI Skydive.

Captures the live Hyprland desktop via `wf-recorder`, streams microphone audio via
`parec` (48 kHz stereo Opus), optionally routes signaling and WebRTC UDP traffic
through an HTTP CONNECT + SOCKS5 UDP ASSOCIATE proxy (or direct with `--no-proxy`),
and executes incoming Skydive commands via the bundled `hypr-cua-mcp` Wayland
input daemon (`native/hypr-input`).
"""

from __future__ import annotations

import argparse
import asyncio
import atexit
import fractions
import json
import logging
import os
import signal
import struct
import subprocess
import sys
import threading
import time
import uuid
from pathlib import Path
from typing import Any

import av
import numpy as np
from aiortc import (
    AudioStreamTrack,
    RTCConfiguration,
    RTCPeerConnection,
    RTCSessionDescription,
    VideoStreamTrack,
)
from aiortc.mediastreams import MediaStreamError
from aiortc.rtcrtpsender import RTCRtpSender
from aiortc.rtp import RTCP_PSFB_FIR, RTCP_PSFB_PLI, RtcpPsfbPacket, RtcpRrPacket, RtcpSrPacket, is_rtcp

SCRIPT_DIR = Path(__file__).resolve().parent
DEFAULT_HYPR_CUA_SRC = SCRIPT_DIR.parents[1] / "hypr-cua-mcp" / "src"
HYPR_CUA_SRC = (
    Path(os.environ["HYPR_CUA_SRC"])
    if os.environ.get("HYPR_CUA_SRC")
    else (DEFAULT_HYPR_CUA_SRC if DEFAULT_HYPR_CUA_SRC.is_dir() else None)
)
for p in (SCRIPT_DIR, *([HYPR_CUA_SRC] if HYPR_CUA_SRC else [])):
    if str(p) not in sys.path:
        sys.path.insert(0, str(p))

from hypr_cua.clipboard import clipboard_clear, clipboard_get, clipboard_set  # noqa: E402
from hypr_cua.coords import CoordSpace  # noqa: E402
from hypr_cua.input_client import InputClient, InputError, _normalize_button  # noqa: E402
from hypr_cua.ipc import HyprlandIPC  # noqa: E402
from probe_webrtc import (  # noqa: E402
    CLIENT_VERSION,
    DEFAULT_PROXY_HOST,
    DEFAULT_PROXY_PORT,
    REALTIME_SD_URL,
    curl_request,
    fetch_credentials,
    fetch_primary_dot_id,
    install_clean_h264_patch,
    install_socks5_ice_patch,
)

log = logging.getLogger("skydive-hypr")

DEFAULT_KEYS = [
    "alt", "backspace", "ctrl", "delete", "down", "end", "enter", "escape",
    "f1", "f2", "f3", "f4", "f5", "f6", "f7", "f8", "f9", "f10", "f11", "f12",
    "home", "left", "pagedown", "pageup", "right", "shift", "space", "tab", "up", "win",
]

HYPR_SESSION_TOOLS: list[dict[str, Any]] = [
    {
        "type": "function",
        "name": "list_windows",
        "description": "List all open Hyprland windows with address, class, title, workspace, pid, and pixel rect.",
        "parameters": {"type": "object", "properties": {}},
    },
    {
        "type": "function",
        "name": "focus_window",
        "description": "Switch to a Hyprland window's workspace and focus it in one step. Provide exactly one selector.",
        "parameters": {
            "type": "object",
            "properties": {
                "address": {"type": "string", "description": "Window address from list_windows (e.g. 0x55a1...)."},
                "class_regex": {"type": "string", "description": "Regex matching Hyprland window class (e.g. kitty, brave)."},
                "title_regex": {"type": "string", "description": "Regex matching window title."},
                "pid": {"type": "integer", "description": "Process ID of the target window."},
            },
        },
    },
    {
        "type": "function",
        "name": "hyprctl",
        "description": "Run a Hyprland IPC command directly (e.g. 'dispatch workspace 2', 'dispatch exec kitty', 'dispatch killactive', 'j/workspaces', 'j/activeworkspace').",
        "parameters": {
            "type": "object",
            "properties": {
                "command": {"type": "string", "description": "Hyprland IPC command string."},
            },
            "required": ["command"],
        },
    },
    {
        "type": "function",
        "name": "clipboard",
        "description": "Read, write, or clear the Wayland clipboard.",
        "parameters": {
            "type": "object",
            "properties": {
                "action": {"type": "string", "description": "One of: get, set, clear."},
                "text": {"type": "string", "description": "UTF-8 text to write when action is 'set'."},
            },
            "required": ["action"],
        },
    },
]


def _normalize_hyprctl(command: str) -> str:
    cmd = command.strip()
    if not cmd:
        raise ValueError("command must not be empty")
    lower = cmd.lower()
    if lower.startswith("j/"):
        return f"j/{cmd[2:]}"
    if lower.startswith(("dispatch ", "batch ", "keyword ", "[[batch]]")):
        return cmd
    if lower.endswith(" -j"):
        return f"j/{cmd[:-3].strip()}"
    if lower.startswith("-j "):
        return f"j/{cmd[3:].strip()}"
    return cmd


def _read_exact(stream: Any, n: int) -> bytes | None:
    chunks: list[bytes] = []
    remaining = n
    while remaining > 0:
        chunk = stream.read(remaining)
        if not chunk:
            return None
        chunks.append(chunk)
        remaining -= len(chunk)
    return b"".join(chunks)


def _stop_proc(proc: subprocess.Popen[Any]) -> None:
    if proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=1.5)
        except subprocess.TimeoutExpired:
            proc.kill()


def _extract_complete_nals(buf: bytearray) -> list[bytes]:
    """Pop all complete Annex-B NAL units from `buf`, leaving the trailing active NAL."""
    positions: list[tuple[int, int]] = []  # (sc_start, nal_start)
    i = 0
    while True:
        j = buf.find(b"\x00\x00\x01", i)
        if j == -1:
            break
        sc_start = j - 1 if (j > 0 and buf[j - 1] == 0) else j
        positions.append((sc_start, j + 3))
        i = j + 3
    if len(positions) < 2:
        return []
    nals = [
        bytes(buf[positions[k][1] : positions[k + 1][0]])
        for k in range(len(positions) - 1)
    ]
    del buf[: positions[-1][0]]
    return nals


ALLOWED_H264_NAL_TYPES = frozenset({1, 5, 7, 8})  # non-IDR, IDR, SPS, PPS (strip SEI/AUD/filler)


class WfRecorderVideoTrack(VideoStreamTrack):
    """Streams live Hyprland desktop frames via `wf-recorder` raw yuv420p stdout."""

    kind = "video"

    def __init__(self, width: int, height: int, fps: int, env: dict[str, str], output: str | None = None) -> None:
        super().__init__()
        self.width = width
        self.height = height
        self.fps = fps
        self._frame_bytes = width * height * 3 // 2
        self._latest: bytes | None = None
        self._event = threading.Event()
        self._closed = False
        self._t0: float | None = None
        self.frames_sent = 0

        cmd = ["wf-recorder", "-y"]
        if output:
            cmd += ["-o", output]
        cmd += [
            "-m", "rawvideo",
            "-c", "rawvideo",
            "-x", "yuv420p",
            "-F", f"fps={fps},scale={width}:{height}",
            "-f", "/dev/stdout",
        ]
        self._proc = subprocess.Popen(
            cmd,
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            bufsize=self._frame_bytes,
        )
        self._thread = threading.Thread(target=self._reader_loop, daemon=True)
        self._thread.start()

    def _reader_loop(self) -> None:
        assert self._proc.stdout is not None
        while not self._closed:
            raw = _read_exact(self._proc.stdout, self._frame_bytes)
            if raw is None:
                self._closed = True
                self._event.set()
                return
            self._latest = raw
            self._event.set()

    async def recv(self) -> av.VideoFrame:
        while not self._event.is_set() and not self._closed:
            await asyncio.to_thread(self._event.wait, 0.2)
        if self._closed:
            raise MediaStreamError("wf-recorder closed")

        raw = self._latest
        self._event.clear()
        assert raw is not None

        if self._t0 is None:
            self._t0 = time.monotonic()

        arr = np.frombuffer(raw, dtype=np.uint8).reshape((self.height * 3 // 2, self.width))
        frame = av.VideoFrame.from_ndarray(arr, format="yuv420p")
        frame.pts = int((time.monotonic() - self._t0) * 90000)
        frame.time_base = fractions.Fraction(1, 90000)
        self.frames_sent += 1
        return frame

    def close(self) -> None:
        self._closed = True
        self._event.set()
        _stop_proc(self._proc)


class WfRecorderNvencTrack(VideoStreamTrack):
    """Streams live pre-encoded H.264 Annex-B Access Units via `wf-recorder -c h264_nvenc`."""

    kind = "video"

    def __init__(
        self,
        width: int,
        height: int,
        fps: int,
        bitrate: int,
        keyint: int,
        env: dict[str, str],
        output: str | None = None,
    ) -> None:
        super().__init__()
        self.width = width
        self.height = height
        self.fps = fps
        self._loop = asyncio.get_running_loop()
        self._queue: asyncio.Queue[tuple[float, bytes] | None] = asyncio.Queue()
        self._closed = False
        self._t0: float | None = None
        self.frames_sent = 0

        level = "4.0" if width * height > 1280 * 720 else "3.1"
        cmd = ["wf-recorder", "-y"]
        if output:
            cmd += ["-o", output]
        cmd += [
            "-m", "h264",
            "-c", "h264_nvenc",
            "-x", "yuv420p",
            "-F", f"fps={fps},scale={width}:{height}",
            "-p", "preset=p3",
            "-p", "tune=ull",
            "-p", "profile=baseline",
            "-p", f"level={level}",
            "-p", "rc=vbr",
            "-p", f"b={bitrate}",
            "-p", f"maxrate={bitrate}",
            "-p", f"bufsize={max(500_000, bitrate // 2)}",
            "-p", "bf=0",
            "-p", f"g={keyint}",
            "-p", "zerolatency=1",
            "-p", "no-scenecut=1",
            "-p", "aud=1",
            "-f", "/dev/stdout",
        ]
        self._proc = subprocess.Popen(
            cmd,
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            bufsize=0,
        )
        self._thread = threading.Thread(target=self._reader_loop, daemon=True)
        self._thread.start()

    def _enqueue(self, item: tuple[float, bytes] | None) -> None:
        if not self._loop.is_closed():
            self._loop.call_soon_threadsafe(self._queue.put_nowait, item)

    def _reader_loop(self) -> None:
        assert self._proc.stdout is not None
        fd = self._proc.stdout.fileno()
        buf = bytearray()
        cur_au: list[bytes] = []
        au_t = time.monotonic()
        try:
            while not self._closed:
                chunk = os.read(fd, 65536)
                if not chunk:
                    break
                buf.extend(chunk)
                for nal in _extract_complete_nals(buf):
                    if not nal:
                        continue
                    nt = nal[0] & 0x1F
                    if nt == 9:  # Access Unit Delimiter marks frame boundary
                        if any((n[0] & 0x1F) in (1, 5) for n in cur_au):
                            au_bytes = b"".join(b"\x00\x00\x00\x01" + n for n in cur_au)
                            self._enqueue((au_t, au_bytes))
                        cur_au = []
                        au_t = time.monotonic()
                    elif nt in ALLOWED_H264_NAL_TYPES:
                        cur_au.append(nal)
        except OSError:
            pass
        finally:
            self._closed = True
            self._enqueue(None)

    async def recv(self) -> av.Packet:
        item = await self._queue.get()
        if item is None:
            raise MediaStreamError("wf-recorder (nvenc) closed")
        au_t, au_bytes = item
        if self._t0 is None:
            self._t0 = au_t
        pkt = av.Packet(au_bytes)
        pkt.pts = int((au_t - self._t0) * 90000)
        pkt.time_base = fractions.Fraction(1, 90000)
        self.frames_sent += 1
        return pkt

    def close(self) -> None:
        self._closed = True
        _stop_proc(self._proc)
        self._enqueue(None)


class PipeWireMicTrack(AudioStreamTrack):
    """Streams live 48 kHz stereo s16 microphone audio via `parec` (20 ms chunks)."""

    kind = "audio"

    def __init__(self, source: str | None = None, on_rms: Any = None) -> None:
        super().__init__()
        self.sample_rate = 48000
        self.samples_per_frame = 960  # 20 ms
        self._chunk_bytes = self.samples_per_frame * 2 * 2
        self._pts = 0
        self._closed = False
        self._on_rms = on_rms
        self.frames_sent = 0

        cmd = [
            "parec",
            "--format=s16le",
            "--rate=48000",
            "--channels=2",
            "--latency-msec=20",
        ]
        if source:
            cmd += ["--device", source]
        self._proc = subprocess.Popen(
            cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            bufsize=self._chunk_bytes,
        )

    async def recv(self) -> av.AudioFrame:
        if self._closed:
            raise MediaStreamError("parec closed")
        assert self._proc.stdout is not None
        raw = await asyncio.to_thread(_read_exact, self._proc.stdout, self._chunk_bytes)
        if raw is None:
            self._closed = True
            raise MediaStreamError("parec exited")

        arr = np.frombuffer(raw, dtype=np.int16).reshape((1, self.samples_per_frame * 2))
        if self._on_rms is not None:
            rms = float(np.sqrt(np.mean(arr.astype(np.float32) ** 2))) / 32768.0
            self._on_rms(rms)
        frame = av.AudioFrame.from_ndarray(arr, format="s16", layout="stereo")
        frame.sample_rate = self.sample_rate
        frame.pts = self._pts
        frame.time_base = fractions.Fraction(1, self.sample_rate)
        self._pts += self.samples_per_frame
        self.frames_sent += 1
        return frame

    def close(self) -> None:
        self._closed = True
        _stop_proc(self._proc)


HYPR_MOD_BITS: tuple[tuple[int, str], ...] = (
    (1, "SHIFT"),
    (2, "CAPS"),
    (4, "CTRL"),
    (8, "ALT"),
    (16, "MOD2"),
    (32, "MOD3"),
    (64, "SUPER"),
    (128, "MOD5"),
)

HYPR_MOD_DISPLAY: tuple[tuple[int, str], ...] = (
    (4, "Ctrl"),
    (1, "Shift"),
    (8, "Alt"),
    (64, "Super"),
)

HYPR_FLAG_MAP: tuple[tuple[str, str], ...] = (
    ("locked", "l"),
    ("mouse", "m"),
    ("release", "r"),
    ("repeat", "e"),
    ("longPress", "o"),
    ("non_consuming", "n"),
    ("has_description", "d"),
)


def _format_hypr_mods(mask: int) -> str:
    return " ".join(name for bit, name in HYPR_MOD_BITS if mask & bit)


def _format_display_mods(mask: int) -> str:
    return "+".join(name for bit, name in HYPR_MOD_DISPLAY if mask & bit)


def _bind_key_spec(b: dict[str, Any]) -> str:
    key = str(b.get("key") or "")
    if key:
        return key
    keycode = int(b.get("keycode") or 0)
    return f"code:{keycode}" if keycode else ""


def _bind_identity(b: dict[str, Any]) -> tuple[int, str, str, str]:
    return (
        int(b.get("modmask") or 0),
        _bind_key_spec(b),
        str(b.get("dispatcher") or ""),
        str(b.get("arg") or ""),
    )


def _should_suspend_bind(b: dict[str, Any]) -> bool:
    if b.get("submap", "") != "":
        return False
    if not _bind_key_spec(b):
        return False
    # Suspend mouse drag/resize binds (bindm, e.g. Alt+Left/RightClick -> frees Blender Alt+Click).
    if b.get("mouse"):
        return True
    key = str(b.get("key") or "")
    if key.startswith("mouse") or key.startswith("XF86"):
        return False
    modmask = int(b.get("modmask") or 0)
    dispatcher = str(b.get("dispatcher") or "")
    return modmask == 0 or bool(modmask & 64) or dispatcher in ("exit", "submap")


def _format_hypr_bind_keyword(b: dict[str, Any]) -> str:
    flags = "".join(flag for field, flag in HYPR_FLAG_MAP if b.get(field))
    if str(b.get("submap_universal", "")).lower() == "true":
        flags += "u"
    mods = _format_hypr_mods(int(b.get("modmask") or 0))
    key = _bind_key_spec(b)
    parts = [mods, key]
    if b.get("has_description"):
        parts.append(str(b.get("description") or ""))
    dispatcher = str(b.get("dispatcher") or "")
    arg = str(b.get("arg") or "")
    if b.get("mouse") and dispatcher == "mouse":
        # Hyprland `bindm` omits the synthetic `mouse` dispatcher and takes `movewindow`/`resizewindow` directly.
        parts.append(arg)
    else:
        parts.append(dispatcher)
        if arg != "":
            parts.append(arg)
    return f"keyword bind{flags} " + ", ".join(parts)


def _format_combo(modmask: int, key: str) -> str:
    label = "Return" if key.upper() == "RETURN" else key
    mods = _format_display_mods(modmask)
    return f"{mods}+{label}" if mods else label


def format_wm_shortcuts(binds: list[dict[str, Any]]) -> str:
    """Summarize active default-submap WM keyboard binds into one prompt line."""
    active = [
        b for b in binds
        if b.get("submap", "") == ""
        and not b.get("mouse")
        and not str(b.get("key") or "").startswith(("mouse", "XF86"))
    ]
    items: list[str] = []

    for disp, verb in (("workspace", "switch workspace"), ("movetoworkspace", "move window to workspace")):
        by_mod: dict[int, list[tuple[str, str]]] = {}
        for b in active:
            if b.get("dispatcher") == disp and b.get("key"):
                by_mod.setdefault(int(b.get("modmask") or 0), []).append((str(b["key"]), str(b.get("arg") or "")))
        for modmask, pairs in by_mod.items():
            keys = [k for k, _ in pairs]
            if len(pairs) >= 9 and set("123456789").issubset(keys):
                suffix = "1..9/0" if "0" in keys else "1..9"
                top = "10" if "0" in keys else "9"
                items.append(f"{_format_combo(modmask, suffix)} {verb} 1..{top}")
            else:
                for k, arg in pairs:
                    items.append(f"{_format_combo(modmask, k)} {verb} {arg}".strip())

    for disp, label in (
        ("killactive", "close window"),
        ("fullscreen", "fullscreen"),
        ("togglefloating", "toggle float"),
        ("pin", "pin window"),
    ):
        for b in active:
            if b.get("dispatcher") == disp and b.get("key"):
                items.append(f"{_format_combo(int(b.get('modmask') or 0), str(b['key']))} {label}")

    focus_by_mod: dict[int, list[str]] = {}
    for b in active:
        if b.get("dispatcher") == "movefocus" and b.get("key"):
            focus_by_mod.setdefault(int(b.get("modmask") or 0), []).append(str(b["key"]))
    for modmask, keys in focus_by_mod.items():
        items.append(f"{_format_combo(modmask, '/'.join(keys))} focus window")

    for b in active:
        if b.get("dispatcher") == "exec" and b.get("key"):
            arg = str(b.get("arg") or "").strip()
            if not arg:
                continue
            combo = _format_combo(int(b.get("modmask") or 0), str(b["key"]))
            low = arg.lower()
            if "kitty" in low or "alacritty" in low or "foot" in low or "wezterm" in low:
                items.append(f"{combo} terminal")
            elif "bemenu" in low or "wofi" in low or "rofi" in low or "fuzzel" in low:
                items.append(f"{combo} app launcher ({arg.split()[0]})")
            else:
                items.append(f"{combo} exec {arg.split()[0]}")

    return "Hyprland WM shortcuts: " + "; ".join(items) + "." if items else ""


class HyprBindSuspender:
    """Temporarily unbinds colliding Hyprland global keybinds and restores them on exit."""

    def __init__(self, ipc: HyprlandIPC, binds: list[dict[str, Any]] | None = None) -> None:
        self.ipc = ipc
        all_binds = binds if binds is not None else ipc.query_json("j/binds")
        default_binds = [b for b in all_binds if b.get("submap", "") == ""]

        # Group by (modmask, key_spec) so `keyword unbind` never drops an unintended sibling bind.
        by_combo: dict[tuple[int, str], list[dict[str, Any]]] = {}
        for b in default_binds:
            key_spec = _bind_key_spec(b)
            if key_spec:
                by_combo.setdefault((int(b.get("modmask") or 0), key_spec), []).append(b)

        self.to_suspend: list[dict[str, Any]] = []
        self.kept: list[dict[str, Any]] = []
        for group in by_combo.values():
            if all(_should_suspend_bind(b) for b in group):
                self.to_suspend.extend(group)
            else:
                self.kept.extend(group)

        self._suspended: list[dict[str, Any]] = []
        self._atexit_registered = False

    def suspend(self) -> int:
        if self._suspended or not self.to_suspend:
            return len(self._suspended)
        if not self._atexit_registered:
            atexit.register(self.restore)
            self._atexit_registered = True

        unbound_combos: set[tuple[int, str]] = set()
        failed_combos: set[tuple[int, str]] = set()
        labels: list[str] = []
        for b in self.to_suspend:
            modmask = int(b.get("modmask") or 0)
            key_spec = _bind_key_spec(b)
            combo = (modmask, key_spec)
            if combo in failed_combos:
                continue
            if combo not in unbound_combos:
                resp = self.ipc.raw(f"keyword unbind {_format_hypr_mods(modmask)}, {key_spec}").strip()
                if resp.lower() != "ok":
                    failed_combos.add(combo)
                    log.warning("Failed to unbind %s: %s", _format_combo(modmask, key_spec), resp)
                    continue
                unbound_combos.add(combo)
                labels.append(_format_combo(modmask, key_spec))
            self._suspended.append(b)

        log.info(
            "Suspended %d colliding Hyprland binds (%s); restored on exit (or `hyprctl reload`).",
            len(self._suspended),
            ", ".join(labels),
        )
        return len(self._suspended)

    def restore(self) -> int:
        if not self._suspended:
            return 0
        pending = list(self._suspended)
        self._suspended.clear()
        try:
            current = {
                _bind_identity(b)
                for b in self.ipc.query_json("j/binds")
                if b.get("submap", "") == ""
            }
        except Exception as exc:
            log.warning("Could not query j/binds before restore (%s); restoring anyway.", exc)
            current = set()

        restored = 0
        failed = 0
        for b in pending:
            if _bind_identity(b) in current:
                continue
            try:
                # Send individual IPC calls (never [[batch]]) so `;` inside exec args stays intact.
                resp = self.ipc.raw(_format_hypr_bind_keyword(b)).strip()
                if resp.lower() == "ok":
                    restored += 1
                else:
                    failed += 1
                    log.warning("Failed to restore bind %s: %s", _format_combo(int(b.get("modmask") or 0), _bind_key_spec(b)), resp)
            except Exception as exc:
                failed += 1
                log.warning("Error restoring bind %s: %s", _format_combo(int(b.get("modmask") or 0), _bind_key_spec(b)), exc)

        if failed:
            log.warning("Restored %d/%d Hyprland binds (%d failed - run `hyprctl reload` to recover).", restored, len(pending), failed)
        else:
            log.info("Restored %d Hyprland binds.", restored)
        return restored


TOAST_SCRIPT = SCRIPT_DIR / "toast_overlay.py"


def _fmt_axis(spec: Any) -> str:
    if isinstance(spec, dict):
        if "absolute" in spec:
            return f"{int(round(float(spec['absolute'])))}"
        if "relative" in spec:
            v = int(round(float(spec["relative"])))
            return f"{v:+d}"
    elif isinstance(spec, (int, float)):
        return f"{int(round(float(spec)))}"
    return "?"


def _pretty_key(name: str) -> str:
    low = name.lower()
    if low in ("ctrl", "alt", "shift", "win", "tab", "enter", "escape", "space", "backspace", "delete"):
        return low.capitalize()
    if low.startswith("f") and low[1:].isdigit():
        return low.upper()
    return name


def _format_command_label(cmd: dict[str, Any], held_keys: list[str], held_buttons: list[str]) -> str | None:
    ctype = str(cmd.get("type") or "")
    if ctype == "computer.move":
        pos = f"({_fmt_axis(cmd.get('x'))}, {_fmt_axis(cmd.get('y'))})"
        if held_buttons:
            return f"Drag {held_buttons[-1]} -> {pos}"
        return f"Move {pos}"
    if ctype == "computer.click":
        return f"Click {cmd.get('button', 'left')}"
    if ctype == "computer.drag":
        return f"Drag {cmd.get('button', 'left')}"
    if ctype == "computer.scroll":
        dy = int(round(float(cmd.get("dy", 0))))
        dx = int(round(float(cmd.get("dx", 0))))
        if dy != 0:
            return f"Scroll {'up' if dy > 0 else 'down'} ({dy:+d})"
        return f"Scroll {'right' if dx > 0 else 'left'} ({dx:+d})"
    if ctype == "computer.hold":
        if "key" in cmd:
            return f"Hold {_pretty_key(str(cmd['key']))}"
        if "button" in cmd:
            return f"Drag {cmd['button']}"
        return "Hold"
    if ctype == "computer.press":
        if "key" in cmd:
            k = _pretty_key(str(cmd["key"]))
            return "+".join([*(_pretty_key(h) for h in held_keys), k]) if held_keys else f"Press {k}"
        if "character" in cmd:
            ch = str(cmd["character"])
            return "+".join([*(_pretty_key(h) for h in held_keys), ch]) if held_keys else f"Press '{ch}'"
        return "Press"
    if ctype == "computer.release":
        return "Release drag" if held_buttons else None
    if ctype == "computer.text":
        text = str(cmd.get("text") or "").replace("\n", " ")
        if len(text) > 34:
            text = text[:31] + "..."
        return f'Type "{text}"'
    if ctype == "computer.sleep":
        return f"Sleep {int(round(float(cmd.get('ms', 0))))} ms"
    if ctype == "computer.wait":
        return "Wait"
    if ctype == "computer.label":
        text = str(cmd.get("text") or "").replace("\n", " ")[:32]
        return f'Label "{text}"' if text else "Label"
    if ctype == "computer.stop":
        return "Done (stopped)"
    if ctype == "computer.hangup":
        return "Agent requested hangup"
    if ctype == "computer.confirm":
        return "Confirmation prompt"
    return ctype.removeprefix("computer.") or "Action"


class ToastClient:
    """Drives the always-on Wayland layer-shell status toast via stdin JSON lines."""

    def __init__(self, ipc: HyprlandIPC, enabled: bool = True, connecting_label: str = "Connecting...") -> None:
        self._ipc = ipc
        self._enabled = enabled
        self._connecting_label = connecting_label
        self._proc: subprocess.Popen[bytes] | None = None
        self._lock = threading.Lock()
        self._state = "connecting"
        self._last_action = connecting_label
        self._guardian_active = False
        self._noise_floor = 0.005
        self._speech_frames = 0
        self._quiet_frames = 0
        self._speaking = False
        self._speech_start = 0.0
        self._last_level_t = 0.0
        self._atexit_registered = False

    def start(self) -> None:
        if not self._enabled or not TOAST_SCRIPT.exists():
            return
        try:
            self._proc = subprocess.Popen(
                ["/usr/bin/python3", str(TOAST_SCRIPT)],
                stdin=subprocess.PIPE,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                env=self._ipc.session.env(),
            )
        except OSError as exc:
            log.warning("Floating toast unavailable (%s); continuing without overlay.", exc)
            self._proc = None
            return
        if not self._atexit_registered:
            atexit.register(self.close)
            self._atexit_registered = True
        self.set_state("connecting", action=self._connecting_label)

    def _send_locked(
        self,
        *,
        state: str | None = None,
        action: str | None = None,
        cmds: int | None = None,
        level: float | None = None,
        reset_timer: bool = False,
    ) -> None:
        if state is not None:
            self._state = state
        if action is not None:
            self._last_action = action
        proc = self._proc
        if proc is None or proc.stdin is None or proc.poll() is not None:
            return
        payload: dict[str, Any] = {}
        if state is not None:
            payload["state"] = state
        if action is not None:
            payload["action"] = action
        if cmds is not None:
            payload["cmds"] = cmds
        if level is not None:
            payload["level"] = round(level, 4)
        if reset_timer:
            payload["reset_timer"] = True
        try:
            proc.stdin.write((json.dumps(payload) + "\n").encode("utf-8"))
            proc.stdin.flush()
        except OSError:
            self._proc = None

    def set_state(
        self,
        state: str,
        action: str | None = None,
        cmds: int | None = None,
        reset_timer: bool = False,
    ) -> None:
        with self._lock:
            if self._guardian_active and state not in ("guardian", "stopped"):
                if action is not None or cmds is not None:
                    self._send_locked(action=action, cmds=cmds)
                return
            self._send_locked(state=state, action=action, cmds=cmds, reset_timer=reset_timer)

    def on_guardian(self, started: bool, outcome: str | None = None) -> None:
        with self._lock:
            if started:
                self._guardian_active = True
                self._send_locked(state="guardian", action="Guardian safety check...", reset_timer=True)
            else:
                self._guardian_active = False
                res = outcome or "done"
                next_state = "thinking" if res == "allowed" else "listening"
                self._send_locked(state=next_state, action=f"Guardian: {res}", reset_timer=True)

    def on_audio_rms(self, rms: float) -> None:
        now = time.monotonic()
        with self._lock:
            threshold = max(0.014, self._noise_floor * 3.0)
            if rms > threshold:
                self._speech_frames += 1
                self._quiet_frames = 0
                if not self._speaking and self._speech_frames >= 3:
                    self._speaking = True
                    self._speech_start = now
                    if not self._guardian_active and self._state in ("listening", "thinking"):
                        self._send_locked(state="hearing", action=self._last_action, level=rms)
                elif self._speaking and (now - self._last_level_t) >= 0.1:
                    self._last_level_t = now
                    self._send_locked(level=rms)
            else:
                self._noise_floor = self._noise_floor * 0.98 + rms * 0.02
                self._speech_frames = 0
                if self._speaking:
                    self._quiet_frames += 1
                    if self._quiet_frames >= 25:
                        spoke_s = now - self._speech_start
                        self._speaking = False
                        self._quiet_frames = 0
                        if not self._guardian_active and self._state in ("hearing", "thinking"):
                            if spoke_s >= 0.25:
                                self._send_locked(
                                    state="thinking",
                                    action="Waiting for model...",
                                    level=0.0,
                                    reset_timer=True,
                                )
                            elif self._state == "hearing":
                                self._send_locked(state="listening", level=0.0)

    def close(self) -> None:
        with self._lock:
            proc = self._proc
            self._proc = None
        if proc is None:
            return
        try:
            if proc.stdin is not None:
                proc.stdin.close()
        except OSError:
            pass
        _stop_proc(proc)


class HyprDispatcher:
    """Executes Skydive computer.* commands via a Wayland InputClient."""

    def __init__(
        self,
        ipc: HyprlandIPC,
        input_client: InputClient,
        coord_space: CoordSpace,
        desktop_coord_space: CoordSpace | None = None,
        toast: ToastClient | None = None,
        tools_enabled: bool = False,
    ) -> None:
        self.ipc = ipc
        self.input = input_client
        self.cs = coord_space
        self.desktop_cs = desktop_coord_space or coord_space
        self.toast = toast
        self.tools_enabled = tools_enabled
        self._held_keys: list[str] = []
        self._held_buttons: list[str] = []
        self.cmds_ok = 0
        self.cmds_err = 0

    def _current_canonical_cursor(self) -> tuple[float, float]:
        pos = self.ipc.cursor_pos()
        return self.cs.logical_to_canonical(float(pos["x"]), float(pos["y"]))

    def _resolve_axis(self, spec: Any, current: float, limit: int) -> float:
        if isinstance(spec, dict):
            if "absolute" in spec:
                val = float(spec["absolute"])
            elif "relative" in spec:
                val = current + float(spec["relative"])
            else:
                val = current
        elif isinstance(spec, (int, float)):
            val = float(spec)
        else:
            val = current
        return max(0.0, min(float(limit - 1), val))

    def _exec_sync(self, cmd: dict[str, Any]) -> None:
        ctype = cmd.get("type", "")

        if ctype == "computer.move":
            cx, cy = self._current_canonical_cursor()
            nx = self._resolve_axis(cmd.get("x"), cx, self.cs.width)
            ny = self._resolve_axis(cmd.get("y"), cy, self.cs.height)
            lx, ly = self.cs.canonical_to_logical(nx, ny)
            dx, dy = self.desktop_cs.logical_to_canonical(lx, ly)
            self.input.move(dx, dy, self.desktop_cs)

        elif ctype == "computer.click":
            btn = _normalize_button(cmd.get("button", "left"))
            with self.input._operation():
                self.input._send(f"CLICK {btn} 1")

        elif ctype == "computer.drag":
            btn = _normalize_button(cmd.get("button", "left"))
            self.input.mouse_down(self.desktop_cs, button=btn)

        elif ctype == "computer.scroll":
            # Skydive uses dy < 0 for scroll down; hypr-input uses scroll_y > 0 for down.
            dy = float(cmd.get("dy", 0))
            dx = float(cmd.get("dx", 0))
            if dy != 0 or dx != 0:
                self.input.scroll(self.desktop_cs, scroll_y=-dy, scroll_x=-dx)

        elif ctype == "computer.hold":
            if "key" in cmd:
                self.input.key_down(str(cmd["key"]))
            elif "button" in cmd:
                self.input.mouse_down(self.desktop_cs, button=str(cmd["button"]))

        elif ctype == "computer.press":
            target = cmd.get("key") if "key" in cmd else cmd.get("character")
            if target is not None:
                text_val = str(target)
                try:
                    self.input.keypress(text_val)
                except (InputError, ValueError):
                    self.input.type_text(text_val)

        elif ctype == "computer.release":
            self.input._safe_release_all()

        elif ctype == "computer.text":
            text = str(cmd.get("text", ""))
            if text:
                self.input.type_text(text)

        elif ctype in (
            "computer.stop", "computer.hangup", "computer.inspect",
            "computer.box", "computer.rect", "computer.fill", "computer.line",
            "computer.platter", "computer.circle", "computer.arc",
            "computer.polyline", "computer.label", "computer.annotations.clear",
            "computer.canvas", "computer.canvas.list", "computer.ink",
            "computer.angle", "computer.confirm.cancel",
        ):
            log.info("CMD (noop/log): %s", json.dumps(cmd))

        else:
            log.warning("Unhandled command type: %s", json.dumps(cmd))

    def _exec_tool_sync(self, name: str, arguments: dict[str, Any]) -> dict[str, Any]:
        if name == "list_windows":
            clients = self.ipc.clients()
            active = self.ipc.active_window()
            active_addr = active.get("address") if isinstance(active, dict) else None
            windows = []
            for c in clients:
                at = c.get("at") or [0, 0]
                sz = c.get("size") or [0, 0]
                ws = c.get("workspace") or {}
                windows.append({
                    "address": c.get("address"),
                    "class": c.get("class"),
                    "title": c.get("title"),
                    "workspace": ws.get("id") if isinstance(ws, dict) else ws,
                    "pid": c.get("pid"),
                    "focused": c.get("address") == active_addr,
                    "rect": self.cs.logical_rect_to_canonical(at[0], at[1], sz[0], sz[1]),
                })
            return {"windows": windows}

        if name == "focus_window":
            selectors = []
            if arguments.get("address"):
                selectors.append(f"address:{arguments['address']}")
            if arguments.get("pid") is not None:
                selectors.append(f"pid:{int(arguments['pid'])}")
            if arguments.get("class_regex"):
                selectors.append(f"class:{arguments['class_regex']}")
            if arguments.get("title_regex"):
                selectors.append(f"title:{arguments['title_regex']}")
            if len(selectors) != 1:
                raise ValueError("Provide exactly one of address, class_regex, title_regex, or pid")
            resp = self.ipc.dispatch("focuswindow", selectors[0]).strip()
            active = self.ipc.active_window()
            return {
                "ok": resp.lower() == "ok",
                "selector": selectors[0],
                "response": resp,
                "active_window": {
                    "address": active.get("address"),
                    "class": active.get("class"),
                    "title": active.get("title"),
                    "workspace": (active.get("workspace") or {}).get("id"),
                } if isinstance(active, dict) else None,
            }

        if name == "hyprctl":
            sent = _normalize_hyprctl(str(arguments.get("command", "")))
            raw = self.ipc.raw(sent)
            lower = sent.lower()
            if lower == "dispatch" or lower.startswith("dispatch "):
                return {"ok": raw.strip().lower() == "ok", "command": sent, "output": raw}
            if lower.startswith("j/"):
                try:
                    return {"ok": True, "command": sent, "output": json.loads(raw)}
                except json.JSONDecodeError:
                    return {"ok": True, "command": sent, "output": raw}
            return {"ok": True, "command": sent, "output": raw}

        if name == "clipboard":
            env = self.ipc.session.env()
            action = str(arguments.get("action", "")).strip().lower()
            if action == "get":
                return {"ok": True, "text": clipboard_get(env=env)}
            if action == "set":
                text = str(arguments.get("text", ""))
                clipboard_set(text, env=env)
                return {"ok": True, "length": len(text)}
            if action == "clear":
                clipboard_clear(env=env)
                return {"ok": True}
            raise ValueError(f"Unsupported clipboard action: {action!r}")

        raise ValueError(f"Unknown tool: {name!r}")

    async def handle_tool_call(self, ev: dict[str, Any], send_dc) -> None:
        call_id = ev.get("call_id")
        name = str(ev.get("name", ""))
        if not self.tools_enabled:
            log.warning("Rejected unexpected tool.call %r (--tools is disabled)", name)
            self.cmds_err += 1
            send_dc({
                "type": "tool.result.submit",
                "event_id": str(uuid.uuid4()),
                "call_id": call_id,
                "status": "failed",
                "output": json.dumps({"ok": False, "error": "Tools are disabled (restart with --tools to enable)"}),
            })
            return
        args = ev.get("arguments") or {}
        if isinstance(args, str):
            try:
                args = json.loads(args)
            except json.JSONDecodeError:
                args = {}
        t0 = time.monotonic()
        status = "succeeded"
        if self.toast is not None:
            short_args = json.dumps(args)
            if len(short_args) > 28:
                short_args = short_args[:25] + "..."
            self.toast.set_state("acting", action=f"Tool: {name}({short_args})", cmds=self.cmds_ok)
        try:
            res = await asyncio.to_thread(self._exec_tool_sync, name, args)
            output = json.dumps(res)
            self.cmds_ok += 1
        except Exception as exc:
            status = "failed"
            output = json.dumps({"ok": False, "error": str(exc)})
            self.cmds_err += 1
        dt_ms = (time.monotonic() - t0) * 1000.0
        log.info("TOOL [%s] %s(%s) -> %s (%.1f ms)", call_id, name, json.dumps(args), status, dt_ms)
        send_dc({
            "type": "tool.result.submit",
            "event_id": str(uuid.uuid4()),
            "call_id": call_id,
            "status": status,
            "output": output,
        })
        if self.toast is not None:
            self.toast.set_state("thinking", cmds=self.cmds_ok, reset_timer=True)

    async def handle_batch(self, ev: dict[str, Any], send_dc, on_hangup) -> None:
        results: list[dict[str, Any]] = []
        hangup = False
        stopped = False

        for upd in ev.get("updates", []):
            op = upd.get("op")
            if op == "begin" and self.toast is not None:
                ctype_begin = str(upd.get("command_type") or "").removeprefix("computer.")
                if ctype_begin:
                    self.toast.set_state("acting", action=f"Streaming {ctype_begin}...", cmds=self.cmds_ok)
                continue
            if op != "ready":
                continue
            cid = upd.get("command_id")
            cmd = upd.get("command", {})
            ctype = cmd.get("type", "")

            if ctype == "computer.confirm":
                log.info("CMD [confirm skipped ack]: %s", json.dumps(cmd))
                if self.toast is not None:
                    self.toast.set_state("listening", action="Confirmation prompt", cmds=self.cmds_ok)
                continue

            label = _format_command_label(cmd, self._held_keys, self._held_buttons)
            if ctype == "computer.hold":
                if "key" in cmd and str(cmd["key"]) not in self._held_keys:
                    self._held_keys.append(str(cmd["key"]))
                elif "button" in cmd and str(cmd["button"]) not in self._held_buttons:
                    self._held_buttons.append(str(cmd["button"]))
            elif ctype == "computer.drag":
                btn = str(cmd.get("button", "left"))
                if btn not in self._held_buttons:
                    self._held_buttons.append(btn)
            elif ctype == "computer.release":
                self._held_keys.clear()
                self._held_buttons.clear()

            if self.toast is not None:
                if ctype == "computer.stop":
                    stopped = True
                    self.toast.set_state("listening", action=label, cmds=self.cmds_ok)
                elif ctype == "computer.hangup":
                    self.toast.set_state("stopped", action=label, cmds=self.cmds_ok)
                else:
                    self.toast.set_state("acting", action=label, cmds=self.cmds_ok)

            log.info("EXEC [%s]: %s", cid, json.dumps(cmd))
            status = "succeeded"
            try:
                if ctype == "computer.sleep":
                    ms = float(cmd.get("ms", 0))
                    if ms > 0:
                        await asyncio.sleep(min(ms / 1000.0, 10.0))
                elif ctype == "computer.wait":
                    target_ts = float(cmd.get("timestamp", 0))
                    delay = target_ts - time.monotonic()
                    if delay > 0:
                        await asyncio.sleep(min(delay, 10.0))
                else:
                    await asyncio.to_thread(self._exec_sync, cmd)
                    if ctype == "computer.hangup":
                        hangup = True
            except Exception as exc:
                log.error("EXEC FAILED [%s]: %s", cid, exc)
                status = "failed"

            if status == "succeeded":
                self.cmds_ok += 1
            else:
                self.cmds_err += 1

            results.append({
                "command_id": cid,
                "status": status,
                "timestamp": round(time.monotonic(), 6),
            })

        if results:
            send_dc({
                "type": "computer.command.results",
                "event_id": str(uuid.uuid4()),
                "results": results,
            })
        if hangup:
            log.info("Agent requested session end (computer.hangup); stopping.")
            on_hangup()
        elif results and not stopped and self.toast is not None:
            self.toast.set_state("thinking", cmds=self.cmds_ok, reset_timer=True)


def _select_capture_monitor(
    monitors: list[dict[str, Any]], output_name: str | None
) -> tuple[list[dict[str, Any]], dict[str, Any]]:
    active = [m for m in monitors if not m.get("disabled", False)]
    if not active:
        raise RuntimeError("No active Hyprland monitors found")
    if output_name:
        for mon in active:
            if mon.get("name") == output_name:
                return active, mon
        available = ", ".join(str(m.get("name")) for m in active)
        raise RuntimeError(f"Unknown Hyprland output {output_name!r}; available outputs: {available}")
    for mon in active:
        if mon.get("focused"):
            return active, mon
    return active, active[0]


async def run(args: argparse.Namespace) -> None:
    token, acct_id = fetch_credentials(args)

    if args.no_proxy:
        proxy_url = None
    else:
        install_socks5_ice_patch(args.proxy_host, args.proxy_port)
        proxy_url = f"http://{args.proxy_host}:{args.proxy_port}"
    install_clean_h264_patch(bitrate=args.bitrate, keyint=max(10, args.fps * 2), fps=args.fps)

    ipc = HyprlandIPC()
    mons = ipc.monitors()
    active_mons, selected_mon = _select_capture_monitor(mons, args.output)
    output_name = str(selected_mon["name"])
    desktop_cs = CoordSpace.from_monitors(active_mons, max_dim=0)
    cs = CoordSpace.from_monitors([selected_mon], max_dim=args.max_dim)
    # Ensure even dimensions for H.264 yuv420p
    vid_w = cs.width - (cs.width % 2)
    vid_h = cs.height - (cs.height % 2)
    log.info(
        "Hyprland discovered: output=%s logical=%.0fx%.0f -> video=%dx%d @ %d fps (%d active monitor%s)",
        output_name, cs.logical_width, cs.logical_height, vid_w, vid_h, args.fps,
        len(active_mons), "" if len(active_mons) == 1 else "s",
    )

    input_client = InputClient(ipc)
    try:
        input_client.ping()
    except InputError as exc:
        if not input_client.binary_path.exists():
            raise RuntimeError(
                f"hypr-input binary not found at {input_client.binary_path}. "
                f"Build it first with: make -C {input_client.binary_path.parent}"
            ) from exc
        raise
    log.info("hypr-input daemon READY")

    all_binds = ipc.query_json("j/binds")
    bind_suspender = HyprBindSuspender(ipc, all_binds)
    wm_shortcuts_line = format_wm_shortcuts(bind_suspender.kept)
    toast = ToastClient(
        ipc,
        enabled=not args.no_toast,
        connecting_label="Connecting..." if args.no_proxy else "Connecting via proxy...",
    )
    pc: RTCPeerConnection | None = None
    video_track: WfRecorderVideoTrack | WfRecorderNvencTrack | None = None
    mic_track: PipeWireMicTrack | None = None
    worker_task: asyncio.Task[None] | None = None
    stats_task: asyncio.Task[None] | None = None
    stop_ev = asyncio.Event()

    async def _cleanup() -> None:
        stop_ev.set()
        for t in (worker_task, stats_task):
            if t is not None:
                t.cancel()
                try:
                    await t
                except asyncio.CancelledError:
                    pass
        if video_track is not None:
            video_track.close()
        if mic_track is not None:
            mic_track.close()
        input_client._safe_release_all()
        input_client.close()
        bind_suspender.restore()
        toast.close()
        if pc is not None:
            await pc.close()

    try:
        toast.start()

        dot_id = args.dot_id
        if args.use_primary_dot and not dot_id:
            dot_id = await asyncio.to_thread(fetch_primary_dot_id, token, acct_id, proxy_url)
            log.info("Primary dot_id: %s", dot_id)

        pc = RTCPeerConnection(RTCConfiguration(iceServers=[]))

        audio_tx = pc.addTransceiver("audio", direction="sendrecv")
        opus_codecs = [c for c in RTCRtpSender.getCapabilities("audio").codecs if c.mimeType.lower() == "audio/opus"]
        if opus_codecs:
            audio_tx.setCodecPreferences(opus_codecs)

        video_tx = pc.addTransceiver("video", direction="sendonly")
        h264_codecs = [c for c in RTCRtpSender.getCapabilities("video").codecs if c.mimeType.lower() == "video/h264"]
        if h264_codecs:
            video_tx.setCodecPreferences(h264_codecs)

        dc = pc.createDataChannel("", negotiated=True, id=0, ordered=True)

        session_created_ev = asyncio.Event()
        cmd_queue: asyncio.Queue[dict[str, Any]] = asyncio.Queue()

        loop = asyncio.get_running_loop()
        for sig in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
            loop.add_signal_handler(sig, stop_ev.set)

        def send_dc(obj: dict[str, Any]) -> None:
            if dc.readyState != "open":
                return
            dc.send(json.dumps(obj))

        @dc.on("open")
        def on_open() -> None:
            log.info("DataChannel OPEN")

        @dc.on("close")
        def on_close() -> None:
            log.info("DataChannel CLOSED")
            stop_ev.set()

        @dc.on("message")
        def on_message(msg: str | bytes) -> None:
            text = msg.decode("utf-8", errors="replace") if isinstance(msg, bytes) else msg
            try:
                ev = json.loads(text)
            except json.JSONDecodeError:
                log.warning("Non-JSON DC message: %s", text[:300])
                return
            ev_type = ev.get("type")
            if ev_type == "session.created":
                sess = ev.get("session", {})
                log.info("session.created (id=%s tools=%s)", sess.get("id"), sess.get("tools"))
                session_created_ev.set()
            elif ev_type in ("computer.commands", "tool.call"):
                cmd_queue.put_nowait(ev)
            elif ev_type == "computer.safety.started":
                log.info("EVENT [%s]: %s", ev_type, json.dumps(ev)[:400])
                toast.on_guardian(True)
            elif ev_type == "computer.safety.finished":
                log.info("EVENT [%s]: %s", ev_type, json.dumps(ev)[:400])
                toast.on_guardian(False, outcome=str(ev.get("outcome") or "done"))
            elif ev_type == "computer.inspect.started":
                log.info("EVENT [%s]: %s", ev_type, json.dumps(ev)[:400])
                toast.set_state("acting", action="Inspecting UI...")
            elif ev_type == "error":
                log.error("SERVER ERROR: %s", json.dumps(ev))
                toast.set_state("stopped", action=f"Error: {ev.get('error', {}).get('code', 'server')}")
            elif ev_type == "session.closed":
                log.info("session.closed: %s", json.dumps(ev))
                toast.set_state("stopped", action=f"Closed ({ev.get('reason', 'server')})")
                stop_ev.set()
            else:
                log.info("EVENT [%s]: %s", ev_type, json.dumps(ev)[:400])

        offer = await pc.createOffer()
        await pc.setLocalDescription(offer)

        context_lines = [
            f"Screen: {vid_w}x{vid_h}. Coordinates are pixels in the image.",
            "Cursor motion",
            "The Cursor speed preset at session start is fast. Fast moves immediately.",
            "OS: Linux (Hyprland / Wayland). Use standard Ctrl shortcuts (Ctrl+C, Ctrl+V, Ctrl+W, Ctrl+T, Ctrl+L).",
        ]
        if not args.no_toast:
            context_lines.append("Ignore the small status overlay pill centered at the top edge of the screen.")
        if wm_shortcuts_line:
            context_lines.append(wm_shortcuts_line)
        if args.tools:
            context_lines.append(
                "Use the list_windows, focus_window, hyprctl, and clipboard tools for fast window/workspace switching, launching apps, and clipboard I/O instead of guessing workspace hotkeys."
            )

        session_obj: dict[str, Any] = {
            "type": "skydive",
            "context": "\n".join(context_lines),
            "computer": {
                "platform": "windows",
                "reasoning_effort": args.reasoning_effort,
                "timing": {
                    "sleep_mode": "relative",
                    "client_monotonic": True,
                    "client_action_freshness": True,
                },
                "keyboard": {
                    "keys": DEFAULT_KEYS,
                    "symbolic_hotkeys": [],
                },
                "previews": ["label_text"],
                "command_extensions": ["confirm", "hangup"],
            },
            "tools": HYPR_SESSION_TOOLS if args.tools else [],
        }
        if dot_id:
            session_obj["dot_id"] = dot_id

        body = json.dumps({
            "session": session_obj,
            "transport": {
                "type": "webrtc",
                "dcid": 0,
                "sdp": pc.localDescription.sdp,
            },
        })

        t0 = time.monotonic()
        status, _, resp_body = await asyncio.to_thread(
            curl_request,
            "POST",
            REALTIME_SD_URL,
            {
                "Authorization": f"Bearer {token}",
                "ChatGPT-Account-ID": acct_id,
                "OAI-Client-Version": CLIENT_VERSION,
                "User-Agent": "Skydive/1.0 (macOS) SkydiveEvents/1",
                "Content-Type": "application/json",
            },
            proxy_url,
            body,
        )
        log.info("POST /realtime/sd -> %s (%.0f ms)", status, (time.monotonic() - t0) * 1000)
        try:
            resp = json.loads(resp_body)
        except json.JSONDecodeError as exc:
            raise RuntimeError(f"Non-JSON signaling response ({status}): {resp_body[:300]}") from exc
        if "transport" not in resp:
            log.error("Signaling error: %s", json.dumps(resp, indent=2))
            await _cleanup()
            return

        await pc.setRemoteDescription(RTCSessionDescription(sdp=resp["transport"]["sdp"], type="answer"))
    except BaseException:
        await _cleanup()
        raise

    dispatcher = HyprDispatcher(
        ipc,
        input_client,
        cs,
        desktop_coord_space=desktop_cs,
        toast=toast,
        tools_enabled=args.tools,
    )

    async def dispatch_worker() -> None:
        while not stop_ev.is_set():
            try:
                ev = await asyncio.wait_for(cmd_queue.get(), timeout=0.5)
            except asyncio.TimeoutError:
                continue
            if ev.get("type") == "tool.call":
                await dispatcher.handle_tool_call(ev, send_dc)
            else:
                await dispatcher.handle_batch(ev, send_dc, stop_ev.set)

    worker_task = asyncio.create_task(dispatch_worker())

    async def stats_worker() -> None:
        interval = args.stats_interval
        if interval <= 0:
            return
        prev_t = time.monotonic()
        prev_v_bytes = 0
        prev_v_pkts = 0
        prev_v_frames = 0
        prev_v_nack = 0
        prev_v_lost = 0
        prev_a_bytes = 0
        prev_a_pkts = 0
        prev_a_lost = 0

        while not stop_ev.is_set():
            try:
                await asyncio.wait_for(stop_ev.wait(), timeout=interval)
                return
            except asyncio.TimeoutError:
                pass

            now = time.monotonic()
            dt = max(now - prev_t, 1e-3)
            stats = await pc.getStats()

            v_out = a_out = v_rem = a_rem = None
            for st in stats.values():
                kind = getattr(st, "kind", None)
                if st.type == "outbound-rtp":
                    if kind == "video":
                        v_out = st
                    elif kind == "audio":
                        a_out = st
                elif st.type == "remote-inbound-rtp":
                    if kind == "video":
                        v_rem = st
                    elif kind == "audio":
                        a_rem = st

            ice_rtt_ms: float | None = None
            for tx in pc.getTransceivers():
                if tx.sender and tx.sender.transport:
                    ice_t = tx.sender.transport.transport
                    if hasattr(ice_t, "_connection"):
                        for pair in ice_t._connection.get_statistics():
                            if pair.selected and pair.current_round_trip_time is not None:
                                ice_rtt_ms = pair.current_round_trip_time * 1000.0
                                break
                        break

            v_bytes = getattr(v_out, "bytesSent", 0) if v_out else 0
            v_pkts = getattr(v_out, "packetsSent", 0) if v_out else 0
            v_frames = video_track.frames_sent if video_track else 0
            v_nack = getattr(v_out, "nackCount", 0) if v_out else 0
            v_kbps = (v_bytes - prev_v_bytes) * 8.0 / dt / 1000.0
            v_pps = (v_pkts - prev_v_pkts) / dt
            v_fps = (v_frames - prev_v_frames) / dt

            a_bytes = getattr(a_out, "bytesSent", 0) if a_out else 0
            a_pkts = getattr(a_out, "packetsSent", 0) if a_out else 0
            a_kbps = (a_bytes - prev_a_bytes) * 8.0 / dt / 1000.0
            a_pps = (a_pkts - prev_a_pkts) / dt

            def _rem_str(rem: Any, prev_lost: int) -> tuple[str, int]:
                if not rem:
                    return "rr=pending", prev_lost
                lost = getattr(rem, "packetsLost", 0) or 0
                dlost = lost - prev_lost
                lost_s = f"{lost}(+{dlost})" if dlost > 0 else f"{lost}"
                fl = (getattr(rem, "fractionLost", 0.0) or 0.0) * 100.0
                jit = (getattr(rem, "jitter", 0.0) or 0.0) * 1000.0
                rtt = getattr(rem, "roundTripTime", None)
                rtt_s = f"{rtt * 1000.0:.0f}ms" if rtt is not None else "-"
                return f"lost={lost_s}/{fl:.1f}% jit={jit:.1f}ms rtt={rtt_s}", lost

            dnack = v_nack - prev_v_nack
            nack_s = f"{v_nack}(+{dnack})" if dnack > 0 else f"{v_nack}"
            v_rem_s, cur_v_lost = _rem_str(v_rem, prev_v_lost)
            a_rem_s, cur_a_lost = _rem_str(a_rem, prev_a_lost)
            ice_s = f"{ice_rtt_ms:.0f}ms" if ice_rtt_ms is not None else "-"
            log.info(
                "STATS | video: %.1ffps %.0fkbps (%.0fpps nack=%s %s) | audio: %.0fkbps (%.0fpps %s) | ice_rtt=%s | cmds=%d(err=%d)",
                v_fps, v_kbps, v_pps, nack_s, v_rem_s,
                a_kbps, a_pps, a_rem_s,
                ice_s, dispatcher.cmds_ok, dispatcher.cmds_err,
            )

            prev_t = now
            prev_v_bytes, prev_v_pkts, prev_v_frames = v_bytes, v_pkts, v_frames
            prev_v_nack, prev_v_lost = v_nack, cur_v_lost
            prev_a_bytes, prev_a_pkts, prev_a_lost = a_bytes, a_pkts, cur_a_lost

    def _attach_rtcp_trace(sender: RTCRtpSender, kind: str) -> None:
        orig_handle = sender._handle_rtcp_packet
        state: dict[str, int | None] = {"lost": None, "seq": None, "sent": None}

        async def _traced_handle(packet: Any) -> None:
            await orig_handle(packet)
            if isinstance(packet, (RtcpRrPacket, RtcpSrPacket)):
                ssrc = getattr(sender, "_ssrc", None)
                sent = getattr(sender, "_RTCRtpSender__packet_count", 0)
                for rep in packet.reports:
                    if rep.ssrc != ssrc:
                        continue
                    prev_lost = state["lost"]
                    prev_seq = state["seq"]
                    prev_sent = state["sent"]
                    dlost = 0 if prev_lost is None else rep.packets_lost - prev_lost
                    dseq = 0 if prev_seq is None else rep.highest_sequence - prev_seq
                    dsent = 0 if prev_sent is None else sent - prev_sent
                    frozen = prev_seq is not None and dseq == 0 and dsent > 0
                    if prev_lost is None or dlost != 0 or rep.fraction_lost > 0 or frozen:
                        tag = " FROZEN" if frozen and dlost == 0 and rep.fraction_lost == 0 else ""
                        log.info(
                            "RTCP-RR [%s]%s lost=%d(%+d) frac=%d/256 hi_seq=%d(%+d) sent=%d(%+d) jit=%d lsr=0x%08x dlsr=%d",
                            kind, tag, rep.packets_lost, dlost, rep.fraction_lost,
                            rep.highest_sequence, dseq, sent, dsent,
                            rep.jitter, rep.lsr, rep.dlsr,
                        )
                    state["lost"] = rep.packets_lost
                    state["seq"] = rep.highest_sequence
                    state["sent"] = sent
            elif isinstance(packet, RtcpPsfbPacket) and packet.fmt in (RTCP_PSFB_PLI, RTCP_PSFB_FIR):
                log.info("RTCP-FB [%s] %s", kind, "PLI" if packet.fmt == RTCP_PSFB_PLI else "FIR")

        sender._handle_rtcp_packet = _traced_handle  # type: ignore[method-assign]

    _attach_rtcp_trace(video_tx.sender, "video")
    _attach_rtcp_trace(audio_tx.sender, "audio")

    def _attach_video_pacer(sender: RTCRtpSender, bitrate: int, pace_mult: float) -> float:
        if pace_mult <= 0 or sender.transport is None:
            return 0.0
        dtls = sender.transport
        orig_send_rtp = dtls._send_rtp
        video_ssrc = getattr(sender, "_ssrc", None)
        rate_bps = max(bitrate * pace_mult, 2_000_000.0)
        rate_Bps = rate_bps / 8.0
        burst_B = 4500.0
        tokens = burst_B
        last_t = time.monotonic()
        pace_lock = asyncio.Lock()

        async def _paced_send_rtp(data: bytes) -> None:
            nonlocal tokens, last_t
            if (
                video_ssrc is not None
                and len(data) >= 12
                and not is_rtcp(data)
                and struct.unpack("!I", data[8:12])[0] == video_ssrc
            ):
                n = float(len(data))
                async with pace_lock:
                    now = time.monotonic()
                    tokens = min(burst_B, tokens + (now - last_t) * rate_Bps)
                    last_t = now
                    if tokens < n:
                        wait_s = (n - tokens) / rate_Bps
                        if wait_s >= 0.0015:
                            await asyncio.sleep(wait_s)
                            now2 = time.monotonic()
                            tokens = min(burst_B, tokens + (now2 - last_t) * rate_Bps)
                            last_t = now2
                    tokens -= n
            await orig_send_rtp(data)

        dtls._send_rtp = _paced_send_rtp  # type: ignore[method-assign]
        return rate_bps

    try:
        if not args.keep_binds:
            bind_suspender.suspend()
        await asyncio.wait_for(session_created_ev.wait(), timeout=15)
        for tx in pc.getTransceivers():
            if tx.sender and tx.sender.transport:
                ice_t = tx.sender.transport.transport
                conn = getattr(ice_t, "_connection", None)
                nom = getattr(conn, "_nominated", {}) if conn else {}
                pair = nom.get(1)
                if pair is not None:
                    log.info("ICE nominated: local=%s -> remote=%s", pair.local_candidate.host, pair.remote_addr)
                break
        pace_bps = _attach_video_pacer(video_tx.sender, args.bitrate, args.pace_mult)
        keyint = max(10, args.fps) if args.nvenc else max(10, args.fps * 2)
        if args.nvenc:
            video_track = WfRecorderNvencTrack(
                vid_w, vid_h, args.fps, args.bitrate, keyint, ipc.session.env(), output=output_name
            )
        else:
            video_track = WfRecorderVideoTrack(
                vid_w, vid_h, args.fps, ipc.session.env(), output=output_name
            )
        video_tx.sender.replaceTrack(video_track)

        if not args.no_mic:
            mic_track = PipeWireMicTrack(source=args.mic_source, on_rms=toast.on_audio_rms)
            audio_tx.sender.replaceTrack(mic_track)

        stats_task = asyncio.create_task(stats_worker())
        toast.set_state("listening", action="Ready - speak anytime" if mic_track else "Ready (no-mic)")

        pace_s = f" pace={pace_bps / 1_000_000:.1f}Mbps" if pace_bps > 0 else " pace=off"
        route_s = "direct" if args.no_proxy else f"via proxy ({args.proxy_host}:{args.proxy_port})"
        log.info(
            "LIVE! Streaming %s %dx%d@%dfps (%s %.1fMbps g=%d%s) + %s %s. Speak anytime (Ctrl+C to stop).",
            output_name, vid_w, vid_h, args.fps,
            "nvenc" if args.nvenc else "x264",
            args.bitrate / 1_000_000,
            keyint,
            pace_s,
            "mic (48kHz Opus)" if mic_track else "no-mic",
            route_s,
        )

        if args.prompt:
            await asyncio.sleep(1.5)
            send_dc({
                "type": "input.text.append",
                "event_id": str(uuid.uuid4()),
                "text": args.prompt,
                "source": "typed",
                "submission_id": str(uuid.uuid4()),
            })
            log.info("Sent initial prompt: %s", args.prompt)
            short_prompt = args.prompt if len(args.prompt) <= 32 else args.prompt[:29] + "..."
            toast.set_state("thinking", action=f'Prompt: "{short_prompt}"', reset_timer=True)

        await stop_ev.wait()
    finally:
        await _cleanup()
        log.info(
            "Stopped cleanly (video_frames=%d, mic_frames=%d).",
            video_track.frames_sent if video_track else 0,
            mic_track.frames_sent if mic_track else 0,
        )


def main() -> None:
    parser = argparse.ArgumentParser(description="Live voice-controlled Hyprland POC via OpenAI Skydive.")
    parser.add_argument("--proxy-host", default=DEFAULT_PROXY_HOST)
    parser.add_argument("--proxy-port", type=int, default=DEFAULT_PROXY_PORT)
    parser.add_argument("--no-proxy", action="store_true", help="Connect directly without an HTTP/SOCKS5 proxy")
    parser.add_argument("--token", help="ChatGPT OAuth access token (or SKYDIVE_TOKEN env)")
    parser.add_argument("--account-id", help="ChatGPT-Account-ID (or SKYDIVE_ACCOUNT_ID env)")
    parser.add_argument("--dot-id", default=None)
    parser.add_argument("--use-primary-dot", action="store_true")
    parser.add_argument("--reasoning-effort", default="high", choices=["xlow", "low", "medium", "high", "xhigh", "2xhigh", "3xhigh"])
    parser.add_argument("--output", default=None, help="Hyprland monitor/output name to capture (default: focused monitor)")
    parser.add_argument("--max-dim", type=int, default=1920)
    parser.add_argument("--fps", type=int, default=10)
    parser.add_argument("--bitrate", type=int, default=4_000_000)
    parser.add_argument("--nvenc", action="store_true", help="Use wf-recorder h264_nvenc pre-encoded passthrough instead of CPU libx264")
    parser.add_argument("--pace-mult", type=float, default=0.0, help="Video RTP pacing multiplier over target bitrate (0=off, default=0.0)")
    parser.add_argument("--tools", action="store_true", help="Enable opt-in Hyprland session.tools (list_windows, focus_window, hyprctl, clipboard)")
    parser.add_argument("--keep-binds", action="store_true", help="Do not temporarily disable colliding Hyprland global keybinds while running")
    parser.add_argument("--no-toast", action="store_true", help="Disable the always-on Wayland floating status toast")
    parser.add_argument("--mic-source", default=None, help="Pulse/PipeWire source name (default: system default mic)")
    parser.add_argument("--no-mic", action="store_true", help="Disable live microphone stream")
    parser.add_argument("--stats-interval", type=float, default=10.0, help="Periodic WebRTC stats log interval in seconds (0=off)")
    parser.add_argument("--prompt", default=None, help="Optional initial typed prompt")
    parser.add_argument("-v", "--verbose", action="store_true")
    args = parser.parse_args()

    logging.basicConfig(
        level=logging.DEBUG if args.verbose else logging.INFO,
        format="%(asctime)s %(levelname)s %(name)s: %(message)s",
    )
    if not args.verbose:
        logging.getLogger("aioice").setLevel(logging.WARNING)
        logging.getLogger("aiortc").setLevel(logging.WARNING)

    asyncio.run(run(args))


if __name__ == "__main__":
    main()
