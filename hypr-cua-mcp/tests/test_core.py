"""Comprehensive unit tests for hypr_cua core modules."""

from __future__ import annotations

import io
import json
import os
import socket
import stat
import subprocess
import sys
import textwrap
import threading
import time
from pathlib import Path
from typing import Any
from unittest.mock import patch

import pytest
from PIL import Image as PILImage

from hypr_cua.capture import MAX_PIXELS, CaptureResult, capture_screen, capture_zoom
from hypr_cua.clipboard import (
    ClipboardError,
    ClipboardSnapshot,
    clipboard_clear,
    clipboard_get,
    clipboard_restore,
    clipboard_set,
    clipboard_snapshot,
)
from hypr_cua.coords import CoordSpace, MonitorBox
from hypr_cua.input_client import InputClient, InputError
from hypr_cua.ipc import HyprlandIPC, HyprlandIPCError, HyprlandSession


# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------


def _make_ppm_bytes(width: int, height: int, color: tuple[int, int, int] = (40, 60, 80)) -> bytes:
    img = PILImage.new("RGB", (width, height), color)
    buf = io.BytesIO()
    img.save(buf, format="PPM")
    return buf.getvalue()


def _start_mock_hypr_socket(
    tmp_path: Path,
    handler: Any,
    signature: str = "test_sig_123",
) -> tuple[HyprlandSession, socket.socket, threading.Thread, threading.Event]:
    sock_dir = tmp_path / "hypr" / signature
    sock_dir.mkdir(parents=True, exist_ok=True)
    sock_path = sock_dir / ".socket.sock"

    server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    server.bind(str(sock_path))
    server.listen(16)
    server.settimeout(0.2)

    stop_event = threading.Event()

    def _serve() -> None:
        while not stop_event.is_set():
            try:
                conn, _ = server.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            with conn:
                cmd = conn.recv(65536).decode("utf-8")
                reply = handler(cmd)
                if isinstance(reply, str):
                    reply = reply.encode("utf-8")
                conn.sendall(reply)

    thread = threading.Thread(target=_serve, daemon=True)
    thread.start()
    session = HyprlandSession(
        xdg_runtime_dir=str(tmp_path),
        signature=signature,
        wayland_display="wayland-test",
    )
    return session, server, thread, stop_event


def _write_mock_daemon(
    tmp_path: Path,
    log_path: Path,
    *,
    fail_on_prefix: str | None = None,
    crash_once_flag: Path | None = None,
    crash_on_prefix: str | None = None,
    honor_sleep: bool = False,
) -> Path:
    script = tmp_path / "mock-hypr-input"
    code = textwrap.dedent(
        f"""\
        #!{sys.executable}
        import os, sys, time
        from pathlib import Path

        log_path = Path({str(log_path)!r})
        fail_prefix = {fail_on_prefix!r}
        crash_flag = Path({str(crash_once_flag)!r}) if {crash_once_flag is not None!r} else None
        crash_prefix = {crash_on_prefix!r}
        honor_sleep = {honor_sleep!r}

        sys.stdout.write("READY\\n")
        sys.stdout.flush()

        for raw in sys.stdin:
            cmd = raw.strip()
            if not cmd:
                continue
            with log_path.open("a", encoding="utf-8") as fh:
                fh.write(cmd + "\\n")
            if crash_flag is not None and crash_prefix and cmd.startswith(crash_prefix):
                if not crash_flag.exists():
                    crash_flag.write_text("crashed", encoding="utf-8")
                    sys.exit(1)
            if cmd == "QUIT":
                sys.stdout.write("OK\\n")
                sys.stdout.flush()
                sys.exit(0)
            if fail_prefix and cmd.startswith(fail_prefix):
                sys.stdout.write(f"ERR rejected {{cmd}}\\n")
                sys.stdout.flush()
                continue
            if honor_sleep and cmd.startswith("SLEEP "):
                ms = int(cmd.split()[1])
                if ms > 0:
                    time.sleep(ms / 1000.0)
            sys.stdout.write("OK\\n")
            sys.stdout.flush()
        """
    )
    script.write_text(code, encoding="utf-8")
    script.chmod(script.stat().st_mode | stat.S_IEXEC)
    return script


# ---------------------------------------------------------------------------
# ipc.py tests
# ---------------------------------------------------------------------------


def test_session_discover_explicit_env_skips_subprocesses(tmp_path: Path) -> None:
    env = {
        "XDG_RUNTIME_DIR": str(tmp_path),
        "HYPRLAND_INSTANCE_SIGNATURE": "explicit_sig",
        "WAYLAND_DISPLAY": "wayland-9",
    }
    with patch("hypr_cua.ipc.subprocess.run") as mock_run:
        sess = HyprlandSession.discover(env)
        mock_run.assert_not_called()

    assert sess.xdg_runtime_dir == str(tmp_path)
    assert sess.signature == "explicit_sig"
    assert sess.wayland_display == "wayland-9"
    assert sess.socket_path == tmp_path / "hypr" / "explicit_sig" / ".socket.sock"


def test_session_discover_via_hyprctl_instances_newest_and_matching_display(tmp_path: Path) -> None:
    # Create live socket only for sig_new and sig_w2
    for sig in ("sig_new", "sig_w2"):
        p = tmp_path / "hypr" / sig
        p.mkdir(parents=True)
        (p / ".socket.sock").touch()

    instances_json = json.dumps(
        [
            {"instance": "sig_old", "pid": 999999, "wl_socket": "wayland-1", "time": 100},
            {"instance": "sig_new", "pid": os.getpid(), "wl_socket": "wayland-1", "time": 200},
            {"instance": "sig_w2", "pid": os.getpid(), "wl_socket": "wayland-2", "time": 150},
        ]
    )

    def _fake_run(cmd: list[str], **kwargs: Any) -> subprocess.CompletedProcess[str]:
        assert cmd == ["hyprctl", "instances", "-j"]
        return subprocess.CompletedProcess(cmd, 0, stdout=instances_json, stderr="")

    with patch("hypr_cua.ipc.subprocess.run", side_effect=_fake_run):
        sess = HyprlandSession.discover({"XDG_RUNTIME_DIR": str(tmp_path)})
        assert sess.signature == "sig_new"
        assert sess.wayland_display == "wayland-1"

        sess2 = HyprlandSession.discover(
            {"XDG_RUNTIME_DIR": str(tmp_path), "WAYLAND_DISPLAY": "wayland-2"}
        )
        assert sess2.signature == "sig_w2"
        assert sess2.wayland_display == "wayland-2"


def test_session_discover_fallback_to_systemctl(tmp_path: Path) -> None:
    def _fake_run(cmd: list[str], **kwargs: Any) -> subprocess.CompletedProcess[str]:
        if cmd[0] == "hyprctl":
            return subprocess.CompletedProcess(cmd, 1, stdout="", stderr="no instances")
        if cmd[0] == "systemctl":
            return subprocess.CompletedProcess(
                cmd,
                0,
                stdout=(
                    f"XDG_RUNTIME_DIR={tmp_path}\n"
                    "HYPRLAND_INSTANCE_SIGNATURE=sd_sig_42\n"
                    "WAYLAND_DISPLAY=wayland-3\n"
                ),
                stderr="",
            )
        raise AssertionError(f"Unexpected cmd: {cmd}")

    with patch("hypr_cua.ipc.subprocess.run", side_effect=_fake_run):
        sess = HyprlandSession.discover({})
    assert sess.xdg_runtime_dir == str(tmp_path)
    assert sess.signature == "sd_sig_42"
    assert sess.wayland_display == "wayland-3"


def test_session_discover_raises_when_nothing_found(tmp_path: Path) -> None:
    def _fail(cmd: list[str], **kwargs: Any) -> subprocess.CompletedProcess[str]:
        return subprocess.CompletedProcess(cmd, 1, stdout="", stderr="fail")

    with patch("hypr_cua.ipc.subprocess.run", side_effect=_fail):
        with pytest.raises(HyprlandIPCError):
            HyprlandSession.discover({"XDG_RUNTIME_DIR": str(tmp_path)})


def test_session_env_guarantees_utf8_locale(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setenv("LANG", "C")
    monkeypatch.setenv("LC_CTYPE", "POSIX")
    monkeypatch.setenv("LC_ALL", "C")
    sess = HyprlandSession("/run/user/1000", "sig1", "wayland-1")
    env = sess.env()
    assert env["XDG_RUNTIME_DIR"] == "/run/user/1000"
    assert env["HYPRLAND_INSTANCE_SIGNATURE"] == "sig1"
    assert env["WAYLAND_DISPLAY"] == "wayland-1"
    assert "utf-8" in env["LANG"].lower()
    assert "utf-8" in env["LC_CTYPE"].lower()
    assert "utf-8" in env["LC_ALL"].lower()


def test_ipc_socket_large_payload_and_methods(tmp_path: Path) -> None:
    # Build >100KB clients list to ensure multi-chunk EOF reading works cleanly
    big_clients = [
        {"address": f"0x{i:x}", "class": "kitty", "title": "X" * 512, "at": [i, 0], "size": [100, 100]}
        for i in range(250)
    ]
    received_cmds: list[str] = []

    def _handler(cmd: str) -> str:
        received_cmds.append(cmd)
        if cmd == "j/monitors":
            return json.dumps([{"name": "HDMI-A-1", "width": 3840, "height": 2160, "scale": 1.0}])
        if cmd == "j/workspaces":
            return json.dumps([{"id": 1, "name": "1"}])
        if cmd == "j/activeworkspace":
            return json.dumps({"id": 1, "name": "1"})
        if cmd == "j/clients":
            return json.dumps(big_clients)
        if cmd == "j/activewindow":
            return json.dumps({"address": "0x1", "class": "zen"})
        if cmd == "j/cursorpos":
            return json.dumps({"x": 420, "y": 310})
        if cmd.startswith("dispatch "):
            return "ok"
        return "unknown"

    session, server, thread, stop = _start_mock_hypr_socket(tmp_path, _handler)
    try:
        ipc = HyprlandIPC(session)
        assert ipc.monitors()[0]["name"] == "HDMI-A-1"
        assert ipc.workspaces() == [{"id": 1, "name": "1"}]
        assert ipc.active_workspace()["id"] == 1
        clients = ipc.clients()
        assert len(clients) == 250
        assert len(json.dumps(clients)) > 100_000
        assert ipc.active_window()["class"] == "zen"
        assert ipc.cursor_pos() == {"x": 420, "y": 310}
        assert ipc.dispatch("focuswindow", "class:zen") == "ok"
        assert ipc.dispatch("togglefloating") == "ok"
        assert ipc.query_json("monitors")[0]["name"] == "HDMI-A-1"
        assert "dispatch focuswindow class:zen" in received_cmds
        assert "dispatch togglefloating" in received_cmds
    finally:
        stop.set()
        server.close()
        thread.join(timeout=2.0)


def test_ipc_missing_socket_raises(tmp_path: Path) -> None:
    ipc = HyprlandIPC(HyprlandSession(str(tmp_path), "missing", "wayland-1"))
    with pytest.raises(HyprlandIPCError):
        ipc.monitors()


# ---------------------------------------------------------------------------
# coords.py tests
# ---------------------------------------------------------------------------


def test_coords_single_4k_monitor_downscale() -> None:
    monitors = [
        {
            "name": "HDMI-A-1",
            "x": 0,
            "y": 0,
            "width": 3840,
            "height": 2160,
            "scale": 1.0,
            "transform": 0,
            "focused": True,
        }
    ]
    cs = CoordSpace.from_monitors(monitors, max_dim=1920)
    assert cs.width == 1920
    assert cs.height == 1080
    assert cs.scale == pytest.approx(0.5)
    assert cs.canonical_to_logical(960, 540) == pytest.approx((1920.0, 1080.0))
    assert cs.logical_to_canonical(1920, 1080) == pytest.approx((960.0, 540.0))

    rect = cs.logical_rect_to_canonical(100, 200, 800, 600)
    assert rect == {"x": 50, "y": 100, "width": 400, "height": 300, "center": [250, 250]}

    # Virtual pointer uses K=1000 over union logical 3840x2160
    assert cs.canonical_to_virtual_pointer(960, 540) == (1920000, 1080000, 3840000, 2160000)
    # Clamping out-of-bounds coords
    assert cs.canonical_to_virtual_pointer(-50, 9999) == (0, 2160000, 3840000, 2160000)

    d = cs.to_dict()
    assert d == {
        "width": 1920,
        "height": 1080,
        "scale": 0.5,
        "max_dim": 1920,
        "logical_origin": [0.0, 0.0],
        "logical_size": [3840.0, 2160.0],
    }
    assert "monitors" not in d
    assert len(cs.monitors) == 1


def test_coords_multimonitor_fractional_rotated_and_negative_offsets() -> None:
    monitors = [
        # Left monitor at negative x, fractional scale 1.5 -> logical 2560x1440
        {
            "name": "DP-1",
            "x": -2560,
            "y": 0,
            "width": 3840,
            "height": 2160,
            "scale": 1.5,
            "transform": 0,
            "focused": False,
        },
        # Primary monitor at (0,0), 1920x1080 @ 1.0 -> logical 1920x1080
        {
            "name": "HDMI-A-1",
            "x": 0,
            "y": 0,
            "width": 1920,
            "height": 1080,
            "scale": 1.0,
            "transform": 0,
            "focused": True,
        },
        # Right portrait monitor rotated 90 deg (transform=1), 2560x1440 @ 1.25 -> swapped logical 1152x2048
        {
            "name": "DP-2",
            "x": 1920,
            "y": -400,
            "width": 2560,
            "height": 1440,
            "scale": 1.25,
            "transform": 1,
            "focused": False,
        },
        # Disabled monitor should be ignored
        {
            "name": "DP-3",
            "x": 9999,
            "y": 0,
            "width": 1920,
            "height": 1080,
            "scale": 1.0,
            "transform": 0,
            "disabled": True,
        },
    ]
    cs = CoordSpace.from_monitors(monitors, max_dim=1920)
    assert len(cs.monitors) == 3
    dp2 = cs.monitor_by_name("DP-2")
    assert dp2.logical_w == pytest.approx(1440 / 1.25)  # 1152.0
    assert dp2.logical_h == pytest.approx(2560 / 1.25)  # 2048.0

    # Union box: x in [-2560, 1920 + 1152 = 3072] -> w = 5632; y in [-400, -400 + 2048 = 1648] -> h = 2048
    assert cs.min_x == pytest.approx(-2560.0)
    assert cs.max_x == pytest.approx(3072.0)
    assert cs.min_y == pytest.approx(-400.0)
    assert cs.max_y == pytest.approx(1648.0)
    assert cs.logical_width == pytest.approx(5632.0)
    assert cs.logical_height == pytest.approx(2048.0)
    assert cs.width == 1920
    assert cs.height == round(2048.0 * (1920.0 / 5632.0))

    # Origin canonical (0,0) -> (-2560, -400) -> virtual pointer (0, 0)
    assert cs.canonical_to_logical(0, 0) == pytest.approx((-2560.0, -400.0))
    assert cs.canonical_to_virtual_pointer(0, 0) == (0, 0, 5632000, 2048000)

    # Bottom-right canonical (width, height) -> (3072, 1648) -> virtual pointer (5632000, 2048000)
    assert cs.canonical_to_logical(cs.width, cs.height) == pytest.approx((3072.0, 1648.0))
    assert cs.canonical_to_virtual_pointer(cs.width, cs.height) == (
        5632000,
        2048000,
        5632000,
        2048000,
    )

    # Logical (0, 0) round-trip
    cx, cy = cs.logical_to_canonical(0.0, 0.0)
    lx, ly = cs.canonical_to_logical(cx, cy)
    assert (lx, ly) == pytest.approx((0.0, 0.0))

    # Monitor lookup error
    with pytest.raises(KeyError):
        cs.monitor_by_name("DP-3")

    d = cs.to_dict()
    assert set(d.keys()) == {
        "width",
        "height",
        "scale",
        "max_dim",
        "logical_origin",
        "logical_size",
    }
    assert "monitors" not in d
    assert d["logical_origin"] == [-2560.0, -400.0]
    assert d["logical_size"] == [5632.0, 2048.0]
    assert d["max_dim"] == 1920
    assert len(cs.monitors) == 3


def test_coords_max_dim_zero_and_errors() -> None:
    monitors = [
        {"name": "eDP-1", "x": 0, "y": 0, "width": 2560, "height": 1440, "scale": 1.0, "transform": 2}
    ]
    cs = CoordSpace.from_monitors(monitors, max_dim=0)
    assert cs.scale == 1.0
    assert cs.width == 2560
    assert cs.height == 1440  # transform=2 (180 deg) does NOT swap

    # 4K (8.29 MP > 8 MP) with max_dim=0 or max_dim=4096 must enforce MAX_PIXELS
    # inside CoordSpace so canonical coords match full-desktop screenshot pixels 1:1.
    for md in (0, 4096):
        cs_4k = CoordSpace.from_monitors(
            [{"name": "HDMI-A-1", "x": 0, "y": 0, "width": 3840, "height": 2160, "scale": 1.0, "transform": 0}],
            max_dim=md,
        )
        assert (cs_4k.width, cs_4k.height) == (3771, 2121)
        assert cs_4k.width * cs_4k.height <= MAX_PIXELS
        assert cs_4k.scale < 1.0
        assert cs_4k.canonical_to_logical(cs_4k.width, cs_4k.height) == pytest.approx((3840.0, 2160.0))

    with pytest.raises(ValueError):
        CoordSpace.from_monitors([])
    with pytest.raises(ValueError):
        CoordSpace.from_monitors([{**monitors[0], "disabled": True}])


# ---------------------------------------------------------------------------
# clipboard.py tests
# ---------------------------------------------------------------------------


def test_clipboard_get_handles_utf8_and_empty_rc1() -> None:
    expected_cmd = ["wl-paste", "--no-newline", "--type", "text/plain"]
    with patch("hypr_cua.clipboard.subprocess.run") as mock_run:
        mock_run.return_value = subprocess.CompletedProcess(
            expected_cmd, 0, stdout="zażółć 🚀".encode("utf-8"), stderr=b""
        )
        assert clipboard_get(env={"WAYLAND_DISPLAY": "wayland-1"}) == "zażółć 🚀"
        assert mock_run.call_args[0][0] == expected_cmd

        # rc=1 covers both empty clipboard and non-text offers (e.g. image/png)
        mock_run.return_value = subprocess.CompletedProcess(
            expected_cmd, 1, stdout=b"", stderr=b"No suitable type of content copied"
        )
        assert clipboard_get() == ""

        mock_run.return_value = subprocess.CompletedProcess(
            expected_cmd, 2, stdout=b"", stderr=b"wayland error"
        )
        with pytest.raises(ClipboardError):
            clipboard_get()


def test_clipboard_set_and_clear_enforce_devnull_and_close_fds() -> None:
    with patch("hypr_cua.clipboard.subprocess.run") as mock_run:
        mock_run.return_value = subprocess.CompletedProcess(["wl-copy"], 0)
        clipboard_set("hello śćł", env={"WAYLAND_DISPLAY": "wayland-1"})

        args, kwargs = mock_run.call_args
        assert args[0] == ["wl-copy"]
        assert kwargs["input"] == "hello śćł".encode("utf-8")
        assert kwargs["stdout"] is subprocess.DEVNULL
        assert kwargs["stderr"] is subprocess.DEVNULL
        assert kwargs["close_fds"] is True
        assert kwargs["start_new_session"] is True
        assert kwargs["env"] == {"WAYLAND_DISPLAY": "wayland-1"}

        mock_run.reset_mock()
        mock_run.return_value = subprocess.CompletedProcess(["wl-copy", "--clear"], 0)
        clipboard_clear(env={"WAYLAND_DISPLAY": "wayland-1"})

        args, kwargs = mock_run.call_args
        assert args[0] == ["wl-copy", "--clear"]
        assert kwargs["stdin"] is subprocess.DEVNULL
        assert kwargs["stdout"] is subprocess.DEVNULL
        assert kwargs["stderr"] is subprocess.DEVNULL
        assert kwargs["close_fds"] is True
        assert kwargs["start_new_session"] is True


def test_clipboard_snapshot_and_restore_preserves_binary_and_skips_meta_types() -> None:
    png_bytes = b"\x89PNG\r\n\x1a\n\x00\x00\x00\rIHDRfake-png-payload"
    calls: list[tuple[list[str], dict[str, Any]]] = []

    def _fake_run(cmd: list[str], **kwargs: Any) -> subprocess.CompletedProcess[bytes]:
        calls.append((cmd, kwargs))
        if cmd == ["wl-paste", "--list-types"]:
            return subprocess.CompletedProcess(
                cmd,
                0,
                stdout=b"TARGETS\nSAVE_TARGETS\nTIMESTAMP\nMULTIPLE\nchromium/x-empty\nimage/png\n",
                stderr=b"",
            )
        if cmd == ["wl-paste", "--no-newline", "--type", "chromium/x-empty"]:
            return subprocess.CompletedProcess(cmd, 0, stdout=b"", stderr=b"")
        if cmd == ["wl-paste", "--no-newline", "--type", "image/png"]:
            return subprocess.CompletedProcess(cmd, 0, stdout=png_bytes, stderr=b"")
        if cmd == ["wl-copy", "--type", "image/png"]:
            return subprocess.CompletedProcess(cmd, 0, stdout=b"", stderr=b"")
        if cmd == ["wl-copy", "--clear"]:
            return subprocess.CompletedProcess(cmd, 0, stdout=b"", stderr=b"")
        raise AssertionError(f"Unexpected cmd: {cmd}")

    env = {"WAYLAND_DISPLAY": "wayland-1"}
    with patch("hypr_cua.clipboard.subprocess.run", side_effect=_fake_run):
        snap = clipboard_snapshot(env=env)
        assert snap == ClipboardSnapshot(mime_type="image/png", data=png_bytes)
        assert not snap.is_empty

        clipboard_restore(snap, env=env)
        restore_cmd, restore_kwargs = calls[-1]
        assert restore_cmd == ["wl-copy", "--type", "image/png"]
        assert restore_kwargs["input"] == png_bytes
        assert restore_kwargs["stdout"] is subprocess.DEVNULL
        assert restore_kwargs["stderr"] is subprocess.DEVNULL
        assert restore_kwargs["close_fds"] is True
        assert restore_kwargs["start_new_session"] is True

        # Empty snapshot restores via wl-copy --clear
        clipboard_restore(ClipboardSnapshot(mime_type=None), env=env)
        clear_cmd, clear_kwargs = calls[-1]
        assert clear_cmd == ["wl-copy", "--clear"]
        assert clear_kwargs["stdin"] is subprocess.DEVNULL
        assert clear_kwargs["stdout"] is subprocess.DEVNULL
        assert clear_kwargs["stderr"] is subprocess.DEVNULL
        assert clear_kwargs["close_fds"] is True
        assert clear_kwargs["start_new_session"] is True

    # Empty clipboard (--list-types rc=1) returns empty snapshot
    with patch(
        "hypr_cua.clipboard.subprocess.run",
        return_value=subprocess.CompletedProcess(["wl-paste", "--list-types"], 1, stdout=b"", stderr=b""),
    ):
        empty_snap = clipboard_snapshot(env=env)
        assert empty_snap.is_empty
        assert empty_snap == ClipboardSnapshot(mime_type=None, data=b"")


# ---------------------------------------------------------------------------
# capture.py tests
# ---------------------------------------------------------------------------


def test_capture_screen_full_formats_overlays_and_mixed_scale() -> None:
    session = HyprlandSession("/run/user/1000", "sig1", "wayland-1")
    ipc = HyprlandIPC(session)

    # Mixed scale: 1x + 2x -> must pass `-s 1` to grim!
    monitors = [
        {"name": "DP-1", "x": 0, "y": 0, "width": 1920, "height": 1080, "scale": 1.0, "transform": 0, "focused": True},
        {"name": "DP-2", "x": 1920, "y": 0, "width": 3840, "height": 2160, "scale": 2.0, "transform": 0, "focused": False},
    ]
    cs = CoordSpace.from_monitors(monitors, max_dim=1920)
    assert cs.width == 1920 and cs.height == 540

    ppm = _make_ppm_bytes(3840, 1080, (20, 20, 20))
    seen_cmds: list[list[str]] = []

    def _fake_grim(cmd: list[str], **kwargs: Any) -> subprocess.CompletedProcess[bytes]:
        seen_cmds.append(cmd)
        return subprocess.CompletedProcess(cmd, 0, stdout=ppm, stderr=b"")

    with patch("hypr_cua.capture.subprocess.run", side_effect=_fake_grim):
        res_webp = capture_screen(ipc, cs, fmt="webp", quality=80, include_cursor=True, grid=100, mark=(500, 250))
        res_jpeg = capture_screen(ipc, cs, fmt="jpeg", quality=85, include_cursor=False)
        res_png = capture_screen(ipc, cs, fmt="png", include_cursor=True)

    assert "-s" in seen_cmds[0] and "1" in seen_cmds[0]
    assert "-c" in seen_cmds[0]
    assert "-c" not in seen_cmds[1]

    for res, expected_mime, expected_pil_fmt in (
        (res_webp, "image/webp", "WEBP"),
        (res_jpeg, "image/jpeg", "JPEG"),
        (res_png, "image/png", "PNG"),
    ):
        assert isinstance(res, CaptureResult)
        assert res.mime_type == expected_mime
        assert (res.width, res.height) == (1920, 540)
        decoded = PILImage.open(io.BytesIO(res.data))
        assert decoded.format == expected_pil_fmt
        assert decoded.size == (1920, 540)
        assert res.metadata["origin_x"] == 0
        assert res.metadata["origin_y"] == 0
        assert res.metadata["scale_x"] == pytest.approx(1.0)
        assert res.metadata["scale_y"] == pytest.approx(1.0)

    # Verify grid/marker visibly modified pixels in the PNG/WebP overlay case
    img_with_overlay = PILImage.open(io.BytesIO(res_webp.data)).convert("RGB")
    # Green crosshair arm around (500 + 10, 250) should have high green channel
    r, g, b = img_with_overlay.getpixel((512, 250))
    assert g > 150 and g > r + 50 and g > b + 50
    assert "monitors" not in res_webp.metadata["coord_space"]


def test_capture_screen_uniform_scale_downscale_and_odd_sizes() -> None:
    session = HyprlandSession("/run/user/1000", "sig1", "wayland-1")
    ipc = HyprlandIPC(session)

    # 1) Uniform-scale 4K -> 1920x1080: must omit `-s` (avoid grim/pixman slow path)
    #    and use exact 2x2 Pillow reduce() fast path.
    cs_4k = CoordSpace.from_monitors(
        [{"name": "HDMI-A-1", "x": 0, "y": 0, "width": 3840, "height": 2160, "scale": 1.0, "transform": 0}],
        max_dim=1920,
    )
    ppm_4k = _make_ppm_bytes(3840, 2160, (30, 90, 150))
    seen_cmds: list[list[str]] = []
    reduce_factors: list[Any] = []
    orig_reduce = PILImage.Image.reduce

    def _spy_reduce(self: PILImage.Image, factor: Any, box: Any = None) -> PILImage.Image:
        reduce_factors.append(factor)
        return orig_reduce(self, factor, box)

    def _fake_grim_4k(cmd: list[str], **kwargs: Any) -> subprocess.CompletedProcess[bytes]:
        seen_cmds.append(cmd)
        return subprocess.CompletedProcess(cmd, 0, stdout=ppm_4k, stderr=b"")

    with (
        patch("hypr_cua.capture.subprocess.run", side_effect=_fake_grim_4k),
        patch.object(PILImage.Image, "reduce", _spy_reduce),
    ):
        res_4k = capture_screen(ipc, cs_4k, fmt="webp", quality=82, include_cursor=True)

    assert seen_cmds[0] == ["grim", "-t", "ppm", "-c", "-"]
    assert "-s" not in seen_cmds[0]
    assert reduce_factors == [(2, 2)]
    assert (res_4k.width, res_4k.height) == (1920, 1080)
    assert res_4k.metadata["scale_x"] == pytest.approx(1.0)
    assert res_4k.metadata["scale_y"] == pytest.approx(1.0)
    assert "monitors" not in res_4k.metadata["coord_space"]
    decoded_4k = PILImage.open(io.BytesIO(res_4k.data))
    assert decoded_4k.format == "WEBP"
    assert decoded_4k.size == (1920, 1080)

    # 2) Uniform-scale multi-monitor (both scale=1.0) also omits `-s` and hits reduce((2, 2))
    cs_dual = CoordSpace.from_monitors(
        [
            {"name": "DP-1", "x": 0, "y": 0, "width": 1920, "height": 1080, "scale": 1.0, "transform": 0},
            {"name": "DP-2", "x": 1920, "y": 0, "width": 1920, "height": 1080, "scale": 1.0, "transform": 0},
        ],
        max_dim=1920,
    )
    ppm_dual = _make_ppm_bytes(3840, 1080, (50, 50, 50))
    dual_cmds: list[list[str]] = []
    reduce_factors.clear()

    def _fake_grim_dual(cmd: list[str], **kwargs: Any) -> subprocess.CompletedProcess[bytes]:
        dual_cmds.append(cmd)
        return subprocess.CompletedProcess(cmd, 0, stdout=ppm_dual, stderr=b"")

    with (
        patch("hypr_cua.capture.subprocess.run", side_effect=_fake_grim_dual),
        patch.object(PILImage.Image, "reduce", _spy_reduce),
    ):
        res_dual = capture_screen(ipc, cs_dual, fmt="webp")

    assert dual_cmds[0] == ["grim", "-t", "ppm", "-c", "-"]
    assert reduce_factors == [(2, 2)]
    assert (res_dual.width, res_dual.height) == (1920, 540)

    # 3) Odd / non-integer dimensions (e.g. 3440x1440 ultrawide -> 1920x804, and off-by-1px grim buffer)
    #    must fall back to BICUBIC and return exact (coord_space.width, coord_space.height).
    cs_ultra = CoordSpace.from_monitors(
        [{"name": "DP-1", "x": 0, "y": 0, "width": 3440, "height": 1440, "scale": 1.0, "transform": 0}],
        max_dim=1920,
    )
    assert (cs_ultra.width, cs_ultra.height) == (1920, 804)
    ppm_odd = _make_ppm_bytes(1921, 805, (60, 70, 80))
    resize_calls: list[tuple[tuple[int, int], Any]] = []
    orig_resize = PILImage.Image.resize

    def _spy_resize(
        self: PILImage.Image,
        size: tuple[int, int],
        resample: Any = None,
        box: Any = None,
        reducing_gap: Any = None,
    ) -> PILImage.Image:
        resize_calls.append((size, resample))
        return orig_resize(self, size, resample=resample, box=box, reducing_gap=reducing_gap)

    reduce_factors.clear()
    with (
        patch(
            "hypr_cua.capture.subprocess.run",
            return_value=subprocess.CompletedProcess(["grim"], 0, stdout=ppm_odd, stderr=b""),
        ),
        patch.object(PILImage.Image, "reduce", _spy_reduce),
        patch.object(PILImage.Image, "resize", _spy_resize),
    ):
        res_odd = capture_screen(ipc, cs_ultra, fmt="webp")

    assert reduce_factors == []
    assert resize_calls == [((1920, 804), PILImage.Resampling.BICUBIC)]
    assert (res_odd.width, res_odd.height) == (1920, 804)
    assert PILImage.open(io.BytesIO(res_odd.data)).size == (1920, 804)
    assert res_odd.metadata["scale_x"] == pytest.approx(1.0)
    assert res_odd.metadata["scale_y"] == pytest.approx(1.0)

    # 4) Exact-size match (1920x1080 -> 1920x1080) skips both reduce() and resize()
    cs_fhd = CoordSpace.from_monitors(
        [{"name": "HDMI-A-1", "x": 0, "y": 0, "width": 1920, "height": 1080, "scale": 1.0, "transform": 0}],
        max_dim=1920,
    )
    ppm_fhd = _make_ppm_bytes(1920, 1080, (15, 25, 35))
    resize_calls.clear()
    reduce_factors.clear()
    with (
        patch(
            "hypr_cua.capture.subprocess.run",
            return_value=subprocess.CompletedProcess(["grim"], 0, stdout=ppm_fhd, stderr=b""),
        ),
        patch.object(PILImage.Image, "reduce", _spy_reduce),
        patch.object(PILImage.Image, "resize", _spy_resize),
    ):
        res_fhd = capture_screen(ipc, cs_fhd, fmt="webp")

    assert reduce_factors == []
    assert resize_calls == []
    assert (res_fhd.width, res_fhd.height) == (1920, 1080)


def test_capture_webp_uses_fast_method_2() -> None:
    session = HyprlandSession("/run/user/1000", "sig1", "wayland-1")
    ipc = HyprlandIPC(session)
    cs = CoordSpace.from_monitors(
        [{"name": "HDMI-A-1", "x": 0, "y": 0, "width": 1920, "height": 1080, "scale": 1.0, "transform": 0}],
        max_dim=1920,
    )
    ppm = _make_ppm_bytes(1920, 1080, (10, 20, 30))
    save_kwargs: list[dict[str, Any]] = []
    orig_save = PILImage.Image.save

    def _spy_save(self: PILImage.Image, fp: Any, format: Any = None, **params: Any) -> None:
        save_kwargs.append({"format": format, **params})
        orig_save(self, fp, format=format, **params)

    with (
        patch(
            "hypr_cua.capture.subprocess.run",
            return_value=subprocess.CompletedProcess(["grim"], 0, stdout=ppm, stderr=b""),
        ),
        patch.object(PILImage.Image, "save", _spy_save),
    ):
        capture_screen(ipc, cs, fmt="webp", quality=82)

    assert save_kwargs == [{"format": "WEBP", "quality": 82, "method": 2}]


def test_capture_screen_single_monitor_and_8mp_cap() -> None:
    session = HyprlandSession("/run/user/1000", "sig1", "wayland-1")
    ipc = HyprlandIPC(session)

    monitors = [
        {"name": "DP-1", "x": 0, "y": 0, "width": 1920, "height": 1080, "scale": 1.0, "transform": 0, "focused": True},
        {"name": "DP-2", "x": 1920, "y": 0, "width": 1920, "height": 1080, "scale": 1.0, "transform": 0, "focused": False},
    ]
    cs = CoordSpace.from_monitors(monitors, max_dim=1920)
    ppm_mon = _make_ppm_bytes(1920, 1080)

    captured_cmds: list[list[str]] = []

    def _fake_grim(cmd: list[str], **kwargs: Any) -> subprocess.CompletedProcess[bytes]:
        captured_cmds.append(cmd)
        return subprocess.CompletedProcess(cmd, 0, stdout=ppm_mon, stderr=b"")

    with patch("hypr_cua.capture.subprocess.run", side_effect=_fake_grim):
        res = capture_screen(ipc, cs, monitor="DP-2", fmt="png")

    assert captured_cmds[0] == ["grim", "-t", "ppm", "-c", "-o", "DP-2", "-"]
    assert res.width == 960
    assert res.height == 540
    assert res.metadata["origin_x"] == 960
    assert res.metadata["origin_y"] == 0
    assert res.metadata["scale_x"] == pytest.approx(1.0)
    assert res.metadata["scale_y"] == pytest.approx(1.0)

    # Test 8 MP cap on huge unscaled monitor (4096x2560 = 10.48 MP > 8 MP):
    # CoordSpace itself applies MAX_PIXELS so screenshot pixels match canonical 1:1.
    huge_cs = CoordSpace.from_monitors(
        [{"name": "UHD", "x": 0, "y": 0, "width": 4096, "height": 2560, "scale": 1.0, "transform": 0}],
        max_dim=0,
    )
    assert huge_cs.width * huge_cs.height <= MAX_PIXELS
    small_ppm = _make_ppm_bytes(64, 40)
    with patch(
        "hypr_cua.capture.subprocess.run",
        return_value=subprocess.CompletedProcess(["grim"], 0, stdout=small_ppm, stderr=b""),
    ):
        huge_res = capture_screen(ipc, huge_cs, fmt="jpeg")
    assert (huge_res.width, huge_res.height) == (huge_cs.width, huge_cs.height)
    assert huge_res.width * huge_res.height <= MAX_PIXELS
    assert huge_res.metadata["scale_x"] == pytest.approx(1.0)
    assert huge_res.metadata["scale_y"] == pytest.approx(1.0)

    # 4K max_dim=0 (3840x2160 = 8.29 MP) also stays strictly 1:1 at 3771x2121
    uhd_4k_cs = CoordSpace.from_monitors(
        [{"name": "HDMI-A-1", "x": 0, "y": 0, "width": 3840, "height": 2160, "scale": 1.0, "transform": 0}],
        max_dim=0,
    )
    with patch(
        "hypr_cua.capture.subprocess.run",
        return_value=subprocess.CompletedProcess(["grim"], 0, stdout=small_ppm, stderr=b""),
    ):
        uhd_4k_res = capture_screen(ipc, uhd_4k_cs, fmt="webp")
    assert (uhd_4k_res.width, uhd_4k_res.height) == (3771, 2121)
    assert (uhd_4k_cs.width, uhd_4k_cs.height) == (3771, 2121)
    assert uhd_4k_res.metadata["scale_x"] == pytest.approx(1.0)
    assert uhd_4k_res.metadata["scale_y"] == pytest.approx(1.0)


def test_capture_zoom_logical_geometry_and_native_scale() -> None:
    session = HyprlandSession("/run/user/1000", "sig1", "wayland-1")
    ipc = HyprlandIPC(session)

    # Single 4K monitor scaled to 1920x1080 canonical -> 2x native pixels per canonical unit
    cs = CoordSpace.from_monitors(
        [{"name": "HDMI-A-1", "x": 0, "y": 0, "width": 3840, "height": 2160, "scale": 1.0, "transform": 0}],
        max_dim=1920,
    )
    native_ppm = _make_ppm_bytes(800, 600, (10, 10, 10))
    seen_cmds: list[list[str]] = []
    save_kwargs: list[dict[str, Any]] = []
    orig_save = PILImage.Image.save

    def _spy_save(self: PILImage.Image, fp: Any, format: Any = None, **params: Any) -> None:
        save_kwargs.append({"format": format, **params})
        orig_save(self, fp, format=format, **params)

    def _fake_grim(cmd: list[str], **kwargs: Any) -> subprocess.CompletedProcess[bytes]:
        seen_cmds.append(cmd)
        return subprocess.CompletedProcess(cmd, 0, stdout=native_ppm, stderr=b"")

    with (
        patch("hypr_cua.capture.subprocess.run", side_effect=_fake_grim),
        patch.object(PILImage.Image, "save", _spy_save),
    ):
        res = capture_zoom(ipc, cs, x=100, y=200, width=400, height=300, grid=50, mark=(200, 300))
        res_png = capture_zoom(ipc, cs, x=100, y=200, width=400, height=300, fmt="png")

    assert seen_cmds[0] == ["grim", "-t", "ppm", "-c", "-g", "200,400 800x600", "-"]
    assert save_kwargs == [
        {"format": "WEBP", "quality": 90, "method": 2},
        {"format": "PNG", "optimize": False},
    ]

    # Default zoom returns high-quality WebP (quality=90)
    assert (res.width, res.height) == (800, 600)
    assert res.format == "webp"
    assert res.mime_type == "image/webp"
    assert res.metadata["format"] == "webp"
    assert res.metadata["mime_type"] == "image/webp"
    assert res.metadata["origin_x"] == 100
    assert res.metadata["origin_y"] == 200
    assert res.metadata["region_width"] == 400
    assert res.metadata["region_height"] == 300
    assert res.metadata["scale_x"] == pytest.approx(2.0)
    assert res.metadata["scale_y"] == pytest.approx(2.0)

    # Check marker at canonical (200, 300) maps to image pixel ((200-100)*2, (300-200)*2) = (200, 200)
    decoded = PILImage.open(io.BytesIO(res.data))
    assert decoded.format == "WEBP"
    r, g, b = decoded.convert("RGB").getpixel((212, 200))
    assert g > 200 and r < 50 and b < 50

    # Explicit fmt="png" opt-in still returns lossless PNG
    assert (res_png.width, res_png.height) == (800, 600)
    assert res_png.format == "png"
    assert res_png.mime_type == "image/png"
    assert res_png.metadata["format"] == "png"
    assert res_png.metadata["mime_type"] == "image/png"
    decoded_png = PILImage.open(io.BytesIO(res_png.data))
    assert decoded_png.format == "PNG"
    assert decoded_png.getpixel((0, 0)) == (10, 10, 10)

    with pytest.raises(ValueError):
        capture_zoom(ipc, cs, x=0, y=0, width=0, height=100)


# ---------------------------------------------------------------------------
# input_client.py tests
# ---------------------------------------------------------------------------


def _sample_4k_space() -> CoordSpace:
    return CoordSpace.from_monitors(
        [{"name": "HDMI-A-1", "x": 0, "y": 0, "width": 3840, "height": 2160, "scale": 1.0, "transform": 0}],
        max_dim=1920,
    )


def test_input_client_batch_all_actions_and_modifiers(tmp_path: Path) -> None:
    log_path = tmp_path / "cmds.log"
    daemon = _write_mock_daemon(tmp_path, log_path)
    session = HyprlandSession(str(tmp_path), "sig", "wayland-1")
    ipc = HyprlandIPC(session)
    cs = _sample_4k_space()

    client = InputClient(ipc, binary_path=daemon)
    try:
        actions = [
            {"type": "move", "x": 100, "y": 200},
            {"type": "click", "x": 960, "y": 540, "button": "left", "modifiers": ["ctrl", "shift"]},
            {"type": "double_click", "x": 400, "y": 300, "button": "right"},
            {"type": "triple_click", "x": 400, "y": 300},
            {"type": "mouse_down", "x": 50, "y": 60, "button": "middle", "modifiers": ["alt"]},
            {"type": "mouse_up", "button": "middle"},
            {
                "type": "drag",
                "path": [{"x": 100, "y": 100}, {"x": 200, "y": 100}, {"x": 200, "y": 200}],
                "duration_ms": 0,
                "modifiers": ["shift"],
            },
            {"type": "scroll", "x": 500, "y": 500, "direction": "down", "amount": 4, "modifiers": ["ctrl"]},
            {"type": "scroll", "scroll_x": -200, "scroll_y": 300},
            {"type": "type", "text": "hello world", "method": "auto"},
            {"type": "keypress", "keys": ["ctrl", "l"]},
            {"type": "key_down", "key": "Shift_L"},
            {"type": "key_up", "key": "Shift_L"},
            {"type": "hold_key", "key": "Return", "duration_ms": 50},
            {"type": "wait", "ms": 25},
        ]
        result = client.execute_batch(actions, cs)
        assert result["ok"] is True
        assert result["executed"] == len(actions)
        assert result["total"] == len(actions)
        assert result["elapsed_ms"] >= 0
    finally:
        client.close()

    cmds = log_path.read_text(encoding="utf-8").splitlines()
    # Check initial move (100,200 canonical -> 200,400 logical -> 200000,400000)
    assert cmds[0] == "MOVE 200000 400000 3840000 2160000"
    # Check atomic modifier click sequence
    click_idx = cmds.index("CLICK left 1")
    assert cmds[click_idx - 3 : click_idx + 3] == [
        "MOVE 1920000 1080000 3840000 2160000",
        "KEY_DOWN ctrl",
        "KEY_DOWN shift",
        "CLICK left 1",
        "KEY_UP shift",
        "KEY_UP ctrl",
    ]
    assert "CLICK right 2" in cmds
    assert "CLICK left 3" in cmds
    assert "BTN_DOWN middle" in cmds
    assert "BTN_UP middle" in cmds
    # Drag ends at exact final point (200,200 canonical -> 400000,400000)
    assert "MOVE 400000 400000 3840000 2160000" in cmds
    # Scroll direction + pixel delta
    assert "SCROLL 0 4" in cmds
    assert "SCROLL 0 3" in cmds
    assert "SCROLL 1 -2" in cmds
    # Short ASCII auto-type uses TYPE_ASCII without clipboard
    assert f"TYPE_ASCII {'hello world'.encode('ascii').hex()}" in cmds
    assert "KEY_TAP ctrl l" in cmds
    assert "SLEEP 50" in cmds
    assert "SLEEP 25" in cmds
    assert cmds[-1] == "QUIT"


def test_input_client_type_unicode_and_terminal_detection_restores_clipboard(tmp_path: Path) -> None:
    log_path = tmp_path / "cmds.log"
    daemon = _write_mock_daemon(tmp_path, log_path)

    active_class = {"value": "kitty"}

    def _handler(cmd: str) -> str:
        if cmd == "j/activewindow":
            return json.dumps({"address": "0x1", "class": active_class["value"]})
        return "{}"

    session, server, thread, stop = _start_mock_hypr_socket(tmp_path, _handler)
    ipc = HyprlandIPC(session)
    cs = _sample_4k_space()

    clipboard_events: list[tuple[str, Any]] = []
    png_bytes = b"\x89PNG\r\n\x1a\nBINARY_CLIPBOARD"
    current_snap: dict[str, ClipboardSnapshot] = {
        "value": ClipboardSnapshot(mime_type="text/plain", data=b"previous clip")
    }

    def _fake_snapshot(env: Any = None) -> ClipboardSnapshot:
        clipboard_events.append(("snapshot", current_snap["value"]))
        return current_snap["value"]

    def _fake_set(text: str, env: Any = None) -> None:
        clipboard_events.append(("set", text))
        current_snap["value"] = ClipboardSnapshot(mime_type="text/plain", data=text.encode("utf-8"))

    def _fake_restore(snap: ClipboardSnapshot, env: Any = None) -> None:
        clipboard_events.append(("restore", snap))
        current_snap["value"] = snap

    client = InputClient(ipc, binary_path=daemon)
    try:
        with (
            patch("hypr_cua.input_client.clipboard_snapshot", side_effect=_fake_snapshot),
            patch("hypr_cua.input_client.clipboard_set", side_effect=_fake_set),
            patch("hypr_cua.input_client.clipboard_restore", side_effect=_fake_restore),
        ):
            # 1) Polish text into kitty -> ctrl+shift+v + restore previous text snapshot
            r1 = client.execute_batch([{"type": "type", "text": "zażółć gęślą jaźń"}], cs)
            assert r1["ok"] is True

            # 2) Multiline text into browser (zen) with empty clipboard -> ctrl+v + restore empty
            active_class["value"] = "zen"
            current_snap["value"] = ClipboardSnapshot(mime_type=None)
            r2 = client.execute_batch([{"type": "type", "text": "line1\nline2"}], cs)
            assert r2["ok"] is True

            # 3) Polish UTF-8 typing with pre-seeded binary image/png clipboard -> preserves PNG intact!
            current_snap["value"] = ClipboardSnapshot(mime_type="image/png", data=png_bytes)
            r3 = client.execute_batch([{"type": "type", "text": "zażółć gęślą jaźń"}], cs)
            assert r3["ok"] is True
            assert current_snap["value"] == ClipboardSnapshot(mime_type="image/png", data=png_bytes)

            # 4) Explicit paste_combo override
            r4 = client.execute_batch(
                [{"type": "type", "text": "hi", "method": "clipboard", "paste_combo": "shift+Insert"}],
                cs,
            )
            assert r4["ok"] is True
    finally:
        client.close()
        stop.set()
        server.close()
        thread.join(timeout=2.0)

    cmds = log_path.read_text(encoding="utf-8").splitlines()
    assert "KEY_TAP ctrl shift v" in cmds
    assert "KEY_TAP ctrl v" in cmds
    assert "KEY_TAP shift Insert" in cmds
    assert "SLEEP 40" in cmds
    assert "SLEEP 120" in cmds
    assert ("set", "zażółć gęślą jaźń") in clipboard_events
    assert ("restore", ClipboardSnapshot(mime_type="text/plain", data=b"previous clip")) in clipboard_events
    assert ("restore", ClipboardSnapshot(mime_type=None)) in clipboard_events
    assert ("restore", ClipboardSnapshot(mime_type="image/png", data=png_bytes)) in clipboard_events


def test_input_client_fail_fast_calls_release_all(tmp_path: Path) -> None:
    log_path = tmp_path / "cmds.log"
    daemon = _write_mock_daemon(tmp_path, log_path, fail_on_prefix="CLICK")
    session = HyprlandSession(str(tmp_path), "sig", "wayland-1")
    ipc = HyprlandIPC(session)
    cs = _sample_4k_space()

    client = InputClient(ipc, binary_path=daemon)
    try:
        actions = [
            {"type": "key_down", "key": "ctrl"},
            {"type": "move", "x": 100, "y": 100},
            {"type": "click", "x": 200, "y": 200, "modifiers": ["shift"]},
            {"type": "wait", "ms": 999},  # must NOT run
        ]
        res = client.execute_batch(actions, cs)
    finally:
        client.close()

    assert res["ok"] is False
    assert res["executed"] == 2
    assert res["total"] == 4
    assert res["failed_index"] == 2
    assert res["failed_action"] == actions[2]
    assert "ERR rejected CLICK" in res["error"]

    cmds = log_path.read_text(encoding="utf-8").splitlines()
    assert "RELEASE_ALL" in cmds
    assert "SLEEP 999" not in cmds


def test_input_client_auto_restarts_once_on_eof(tmp_path: Path) -> None:
    log_path = tmp_path / "cmds.log"
    crash_flag = tmp_path / "crashed_once"
    daemon = _write_mock_daemon(
        tmp_path,
        log_path,
        crash_once_flag=crash_flag,
        crash_on_prefix="PING",
    )
    session = HyprlandSession(str(tmp_path), "sig", "wayland-1")
    ipc = HyprlandIPC(session)

    client = InputClient(ipc, binary_path=daemon)
    try:
        # First PING crashes daemon -> auto-restarts once -> second PING succeeds!
        client.ping()
        assert crash_flag.exists()
    finally:
        client.close()

    cmds = log_path.read_text(encoding="utf-8").splitlines()
    assert cmds.count("PING") == 2


def test_input_client_thread_safety(tmp_path: Path) -> None:
    log_path = tmp_path / "cmds.log"
    daemon = _write_mock_daemon(tmp_path, log_path)
    session = HyprlandSession(str(tmp_path), "sig", "wayland-1")
    ipc = HyprlandIPC(session)

    client = InputClient(ipc, binary_path=daemon)
    errors: list[Exception] = []

    def _worker() -> None:
        try:
            for _ in range(10):
                client.ping()
        except Exception as exc:
            errors.append(exc)

    try:
        threads = [threading.Thread(target=_worker) for _ in range(4)]
        for t in threads:
            t.start()
        for t in threads:
            t.join(timeout=5.0)
        assert not errors
    finally:
        client.close()

    cmds = log_path.read_text(encoding="utf-8").splitlines()
    assert cmds.count("PING") == 40


def test_input_client_scroll_single_axis_zero_is_noop(tmp_path: Path) -> None:
    log_path = tmp_path / "cmds.log"
    daemon = _write_mock_daemon(tmp_path, log_path)
    session = HyprlandSession(str(tmp_path), "sig", "wayland-1")
    ipc = HyprlandIPC(session)
    cs = _sample_4k_space()

    client = InputClient(ipc, binary_path=daemon)
    try:
        res = client.execute_batch(
            [
                {"type": "scroll", "scroll_y": 0},
                {"type": "scroll", "scroll_x": 0},
                {"type": "scroll", "scroll_x": 0, "scroll_y": 0},
                {"type": "scroll", "x": 100, "y": 200, "scroll_y": 0},
            ],
            cs,
        )
        assert res["ok"] is True
        assert res["executed"] == 4

        bad = client.execute_batch([{"type": "scroll"}], cs)
        assert bad["ok"] is False
        assert bad["failed_index"] == 0
    finally:
        client.close()

    cmds = log_path.read_text(encoding="utf-8").splitlines()
    assert not any(c.startswith("SCROLL ") for c in cmds)
    assert "MOVE 200000 400000 3840000 2160000" in cmds


def test_input_client_type_clipboard_survives_clipboard_snapshot_error(tmp_path: Path) -> None:
    log_path = tmp_path / "cmds.log"
    daemon = _write_mock_daemon(tmp_path, log_path)
    session = HyprlandSession(str(tmp_path), "sig", "wayland-1")
    ipc = HyprlandIPC(session)
    cs = _sample_4k_space()

    set_calls: list[str] = []
    restore_calls: list[ClipboardSnapshot] = []

    client = InputClient(ipc, binary_path=daemon)
    try:
        with (
            patch("hypr_cua.input_client.clipboard_snapshot", side_effect=ClipboardError("wl-paste crashed")),
            patch("hypr_cua.input_client.clipboard_set", side_effect=lambda text, env=None: set_calls.append(text)),
            patch(
                "hypr_cua.input_client.clipboard_restore",
                side_effect=lambda snap, env=None: restore_calls.append(snap),
            ),
        ):
            res = client.execute_batch(
                [{"type": "type", "text": "zażółć", "method": "clipboard"}],
                cs,
            )
            assert res["ok"] is True
    finally:
        client.close()

    # Only the typed text was set; restore/clear was skipped because snapshot failed
    assert set_calls == ["zażółć"]
    assert restore_calls == []
    cmds = log_path.read_text(encoding="utf-8").splitlines()
    assert "KEY_TAP ctrl v" in cmds


def test_input_client_no_replay_on_mid_modifier_drag_or_side_effect_crash(tmp_path: Path) -> None:
    session = HyprlandSession(str(tmp_path), "sig", "wayland-1")
    ipc = HyprlandIPC(session)
    cs = _sample_4k_space()

    # 1) Crash during CLICK while modifier is held -> MUST fail fast without replaying
    #    an unmodified click and without respawning a daemon in _safe_release_all().
    log_mod = tmp_path / "mod.log"
    mod_dir = tmp_path / "mod"
    mod_dir.mkdir()
    daemon_mod = _write_mock_daemon(
        mod_dir,
        log_mod,
        crash_once_flag=mod_dir / "crashed",
        crash_on_prefix="CLICK",
    )
    client_mod = InputClient(ipc, binary_path=daemon_mod)
    try:
        res = client_mod.execute_batch(
            [{"type": "click", "x": 100, "y": 100, "modifiers": ["ctrl"]}],
            cs,
        )
        assert res["ok"] is False
        assert "exited unexpectedly" in res["error"]
        assert client_mod._proc is None  # not respawned by _safe_release_all()
    finally:
        client_mod.close()

    mod_cmds = log_mod.read_text(encoding="utf-8").splitlines()
    assert mod_cmds.count("CLICK left 1") == 1
    assert "RELEASE_ALL" not in mod_cmds

    # 2) Crash mid-drag (after BTN_DOWN) -> MUST fail fast without buttonless replay
    drag_dir = tmp_path / "drag"
    drag_dir.mkdir()
    log_drag = tmp_path / "drag.log"
    drag_script = drag_dir / "mock-drag-crash"
    drag_script.write_text(
        textwrap.dedent(
            f"""\
            #!{sys.executable}
            import sys
            from pathlib import Path
            log_path = Path({str(log_drag)!r})
            saw_btn_down = False
            sys.stdout.write("READY\\n")
            sys.stdout.flush()
            for raw in sys.stdin:
                cmd = raw.strip()
                if not cmd:
                    continue
                with log_path.open("a", encoding="utf-8") as fh:
                    fh.write(cmd + "\\n")
                if cmd.startswith("BTN_DOWN"):
                    saw_btn_down = True
                elif saw_btn_down and cmd.startswith("MOVE"):
                    sys.exit(1)
                sys.stdout.write("OK\\n")
                sys.stdout.flush()
            """
        ),
        encoding="utf-8",
    )
    drag_script.chmod(drag_script.stat().st_mode | stat.S_IEXEC)
    client_drag = InputClient(ipc, binary_path=drag_script)
    try:
        res_drag = client_drag.execute_batch(
            [{"type": "drag", "path": [{"x": 10, "y": 10}, {"x": 200, "y": 200}], "duration_ms": 0}],
            cs,
        )
        assert res_drag["ok"] is False
        assert client_drag._proc is None
    finally:
        client_drag.close()

    drag_cmds = log_drag.read_text(encoding="utf-8").splitlines()
    assert "BTN_UP left" not in drag_cmds
    assert "RELEASE_ALL" not in drag_cmds

    # 3) Crash on side-effecting KEY_TAP EOF -> MUST NOT double-fire
    key_dir = tmp_path / "key"
    key_dir.mkdir()
    log_key = tmp_path / "key.log"
    daemon_key = _write_mock_daemon(
        key_dir,
        log_key,
        crash_once_flag=key_dir / "crashed",
        crash_on_prefix="KEY_TAP",
    )
    client_key = InputClient(ipc, binary_path=daemon_key)
    try:
        with pytest.raises(InputError, match="exited unexpectedly"):
            client_key.keypress(["Return"])
    finally:
        client_key.close()
    assert log_key.read_text(encoding="utf-8").splitlines().count("KEY_TAP Return") == 1

    # 4) Daemon dies externally while key_down is held -> next command refuses silent respawn
    held_dir = tmp_path / "held"
    held_dir.mkdir()
    log_held = tmp_path / "held.log"
    daemon_held = _write_mock_daemon(held_dir, log_held)
    client_held = InputClient(ipc, binary_path=daemon_held)
    try:
        client_held.key_down("ctrl")
        assert client_held._proc is not None
        client_held._proc.kill()
        client_held._proc.wait(timeout=2.0)
        with pytest.raises(InputError, match="lost input state"):
            client_held.click(100, 100, cs)
    finally:
        client_held.close()
    held_cmds = log_held.read_text(encoding="utf-8").splitlines()
    assert "CLICK left 1" not in held_cmds


def test_input_client_uppercase_chord_normalization_and_button_validation(tmp_path: Path) -> None:
    log_path = tmp_path / "cmds.log"
    daemon = _write_mock_daemon(tmp_path, log_path)
    session = HyprlandSession(str(tmp_path), "sig", "wayland-1")
    ipc = HyprlandIPC(session)
    cs = _sample_4k_space()

    client = InputClient(ipc, binary_path=daemon)
    try:
        client.keypress(["ctrl", "T"])
        client.keypress("Ctrl+C")
        client.keypress(["alt", "F"])
        client.keypress(["super", "Q"])
        client.keypress(["ctrl", "shift", "T"])
        client.keypress(["T"])

        # Mismatched X11 numeric button indices (1/2/3) are rejected; evdev codes & names accepted.
        for bad_btn in ("1", "2", "3", 1, 2, 3):
            with pytest.raises(ValueError, match="Unsupported mouse button"):
                client.click(10, 10, cs, button=bad_btn)  # type: ignore[arg-type]
        client.click(10, 10, cs, button="272")
        client.click(10, 10, cs, button="0x111")
    finally:
        client.close()

    cmds = log_path.read_text(encoding="utf-8").splitlines()
    assert "KEY_TAP ctrl t" in cmds
    assert "KEY_TAP ctrl c" in cmds
    assert "KEY_TAP alt f" in cmds
    assert "KEY_TAP super q" in cmds
    assert "KEY_TAP ctrl shift T" in cmds
    assert "KEY_TAP T" in cmds
    assert "CLICK left 1" in cmds
    assert "CLICK right 1" in cmds


def test_input_client_lifecycle_devnull_safe_release_and_kill_timeout(tmp_path: Path) -> None:
    log_path = tmp_path / "cmds.log"
    daemon = _write_mock_daemon(tmp_path, log_path)
    session = HyprlandSession(str(tmp_path), "sig", "wayland-1")
    ipc = HyprlandIPC(session)

    # Dead public helpers removed
    assert not hasattr(HyprlandSession, "event_socket_path")
    assert not hasattr(InputClient, "release_all")

    # 1) Verify stderr=DEVNULL (no undrained pipe)
    popen_kwargs: list[dict[str, Any]] = []
    orig_popen = subprocess.Popen

    def _spy_popen(*args: Any, **kwargs: Any) -> Any:
        popen_kwargs.append(dict(kwargs))
        return orig_popen(*args, **kwargs)

    client = InputClient(ipc, binary_path=daemon)
    try:
        with patch("hypr_cua.input_client.subprocess.Popen", side_effect=_spy_popen):
            client.ping()
        assert popen_kwargs[0]["stderr"] is subprocess.DEVNULL

        # 2) _safe_release_all() with _sent_since_reset=True and dead proc must NOT respawn daemon
        assert client._proc is not None
        client._proc.kill()
        client._proc.wait(timeout=2.0)
        client._sent_since_reset = True
        with patch.object(client, "_start_locked") as mock_start:
            client._safe_release_all()
            mock_start.assert_not_called()
        assert client._sent_since_reset is False
    finally:
        client.close()

    # 3) _kill_proc_locked() still closes streams when proc.wait() raises TimeoutExpired after kill()
    closed: list[str] = []

    class _FakeStream:
        def __init__(self, name: str) -> None:
            self.name = name

        def close(self) -> None:
            closed.append(self.name)

    class _StubbornProc:
        stdin = _FakeStream("stdin")
        stdout = _FakeStream("stdout")
        stderr = None

        def poll(self) -> None:
            return None

        def terminate(self) -> None:
            pass

        def kill(self) -> None:
            pass

        def wait(self, timeout: float | None = None) -> int:
            raise subprocess.TimeoutExpired(["hypr-input"], timeout or 0.5)

    client2 = InputClient(ipc, binary_path=daemon)
    client2._proc = _StubbornProc()  # type: ignore[assignment]
    client2._kill_proc_locked()
    assert client2._proc is None
    assert closed == ["stdin", "stdout"]


def test_input_client_multistep_locking_prevents_interleaving(tmp_path: Path) -> None:
    log_path = tmp_path / "cmds.log"
    daemon = _write_mock_daemon(tmp_path, log_path)
    session = HyprlandSession(str(tmp_path), "sig", "wayland-1")
    ipc = HyprlandIPC(session)
    cs = _sample_4k_space()

    client = InputClient(ipc, binary_path=daemon)
    errors: list[Exception] = []

    def _worker(mod: str) -> None:
        try:
            for _ in range(5):
                client.click(100, 100, cs, modifiers=[mod])
        except Exception as exc:
            errors.append(exc)

    try:
        t1 = threading.Thread(target=_worker, args=("ctrl",))
        t2 = threading.Thread(target=_worker, args=("shift",))
        t1.start()
        t2.start()
        t1.join(timeout=5.0)
        t2.join(timeout=5.0)
        assert not errors
    finally:
        client.close()

    cmds = [c for c in log_path.read_text(encoding="utf-8").splitlines() if c != "QUIT"]
    # Every click is an atomic 4-command group: MOVE, KEY_DOWN <m>, CLICK, KEY_UP <m>
    assert len(cmds) == 40
    for i in range(0, len(cmds), 4):
        assert cmds[i].startswith("MOVE ")
        assert cmds[i + 1].startswith("KEY_DOWN ")
        mod = cmds[i + 1].split()[1]
        assert cmds[i + 2] == "CLICK left 1"
        assert cmds[i + 3] == f"KEY_UP {mod}"


def test_input_client_execute_batch_tracks_last_mutating_mono(tmp_path: Path) -> None:
    log_path = tmp_path / "cmds.log"
    daemon = _write_mock_daemon(tmp_path, log_path, honor_sleep=True)
    session = HyprlandSession(str(tmp_path), "sig", "wayland-1")
    ipc = HyprlandIPC(session)
    cs = _sample_4k_space()

    client = InputClient(ipc, binary_path=daemon)
    try:
        # 1) Wait-only batch must NOT record a mutating timestamp
        res_wait_only = client.execute_batch([{"type": "wait", "ms": 20}], cs)
        assert res_wait_only["ok"] is True
        assert res_wait_only["_last_mutating_mono"] is None

        # 2) Empty batch also returns None
        res_empty = client.execute_batch([], cs)
        assert res_empty["ok"] is True
        assert res_empty["_last_mutating_mono"] is None

        # 3) Mixed [click, wait(80)]: timestamp is recorded immediately after click, BEFORE wait(80)
        t_before = time.monotonic()
        res_click_wait = client.execute_batch(
            [{"type": "click", "x": 100, "y": 100}, {"type": "wait", "ms": 80}],
            cs,
        )
        t_after = time.monotonic()
        assert res_click_wait["ok"] is True
        mono = res_click_wait["_last_mutating_mono"]
        assert isinstance(mono, float)
        assert t_before <= mono <= t_after
        assert (t_after - mono) * 1000.0 >= 65.0

        # 4) [move, wait(60), keypress]: updated after keypress (the later mutating action)
        res_move_wait_key = client.execute_batch(
            [
                {"type": "move", "x": 50, "y": 50},
                {"type": "wait", "ms": 60},
                {"type": "keypress", "keys": ["Return"]},
            ],
            cs,
        )
        t_after_key = time.monotonic()
        assert res_move_wait_key["ok"] is True
        mono_key = res_move_wait_key["_last_mutating_mono"]
        assert isinstance(mono_key, float)
        assert (t_after_key - mono_key) * 1000.0 < 45.0
    finally:
        client.close()

    # 5) Fail-fast after a completed mutating action preserves that action's timestamp
    fail_dir = tmp_path / "fail"
    fail_dir.mkdir()
    daemon_fail = _write_mock_daemon(
        fail_dir,
        fail_dir / "cmds.log",
        fail_on_prefix="KEY_TAP",
        honor_sleep=True,
    )
    client_fail = InputClient(ipc, binary_path=daemon_fail)
    try:
        t0 = time.monotonic()
        res_partial = client_fail.execute_batch(
            [
                {"type": "click", "x": 10, "y": 10},
                {"type": "wait", "ms": 70},
                {"type": "keypress", "keys": ["BadKey"]},
            ],
            cs,
        )
        t1 = time.monotonic()
        assert res_partial["ok"] is False
        assert res_partial["executed"] == 2
        mono_partial = res_partial["_last_mutating_mono"]
        assert isinstance(mono_partial, float)
        assert t0 <= mono_partial <= t1
        assert (t1 - mono_partial) * 1000.0 >= 55.0

        # Failing on the very first action leaves _last_mutating_mono as None
        res_first_fail = client_fail.execute_batch([{"type": "keypress", "keys": ["BadKey"]}], cs)
        assert res_first_fail["ok"] is False
        assert res_first_fail["executed"] == 0
        assert res_first_fail["_last_mutating_mono"] is None
    finally:
        client_fail.close()
