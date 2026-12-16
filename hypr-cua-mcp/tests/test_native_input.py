"""End-to-end tests for native/hypr-input using an isolated headless sway + GTK3 window.

Launches an invisible headless sway instance (WLR_BACKENDS=headless,
WLR_RENDERER=pixman, xwayland disabled) inside a private temporary
XDG_RUNTIME_DIR so the user's live Hyprland desktop is never touched.
"""

from __future__ import annotations

import json
import os
import queue
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path
from typing import Any

import pytest

REPO_ROOT = Path(__file__).resolve().parent.parent
HYPR_INPUT_BIN = REPO_ROOT / "native" / "hypr-input"

# GDK modifier bitmasks (standard GdkModifierType values in GTK3)
GDK_SHIFT_MASK = 1 << 0
GDK_CONTROL_MASK = 1 << 2
GDK_MOD1_MASK = 1 << 3  # Alt
GDK_BUTTON1_MASK = 1 << 8
GDK_SUPER_MASK = 1 << 26
GDK_MOD4_MASK = 1 << 26  # Super/Logo (also bit 6 in some XKB maps)

# Embedded GTK3 Wayland event-recording window script
GTK_WINDOW_SCRIPT = r"""
import json
import sys
import gi

gi.require_version("Gdk", "3.0")
gi.require_version("Gtk", "3.0")
from gi.repository import Gdk, GLib, Gtk


def emit(obj):
    sys.stdout.write(json.dumps(obj) + "\n")
    sys.stdout.flush()


class TestWindow(Gtk.Window):
    def __init__(self):
        super().__init__(title="hypr-input-test")
        self.ready_sent = False
        self.set_decorated(False)
        self.set_default_size(1280, 720)

        self.tv = Gtk.TextView()
        self.tv.set_wrap_mode(Gtk.WrapMode.NONE)
        self.tv.set_accepts_tab(True)
        self.tv.add_events(
            Gdk.EventMask.POINTER_MOTION_MASK
            | Gdk.EventMask.BUTTON_PRESS_MASK
            | Gdk.EventMask.BUTTON_RELEASE_MASK
            | Gdk.EventMask.SCROLL_MASK
            | Gdk.EventMask.SMOOTH_SCROLL_MASK
            | Gdk.EventMask.KEY_PRESS_MASK
            | Gdk.EventMask.KEY_RELEASE_MASK
            | Gdk.EventMask.FOCUS_CHANGE_MASK
        )
        self.tv.connect("motion-notify-event", self.on_motion)
        self.tv.connect("button-press-event", self.on_button_press)
        self.tv.connect("button-release-event", self.on_button_release)
        self.tv.connect("scroll-event", self.on_scroll)
        self.tv.connect("key-press-event", self.on_key_press)
        self.tv.connect("key-release-event", self.on_key_release)
        self.tv.connect("size-allocate", self.on_size_alloc)
        self.tv.connect("focus-in-event", self.on_focus_in)
        self.connect("map-event", self.on_map)

        buf = self.tv.get_buffer()
        buf.connect("changed", self.on_text_changed)

        self.add(self.tv)
        self.connect("destroy", Gtk.main_quit)
        self.show_all()
        self.tv.grab_focus()

    def _maybe_ready(self, alloc=None):
        if alloc is None:
            alloc = self.tv.get_allocation()
        if not self.ready_sent and alloc.width == 1280 and alloc.height == 720:
            self.ready_sent = True
            emit({"type": "ready", "width": alloc.width, "height": alloc.height})

    def on_map(self, widget, event):
        self._maybe_ready()
        return False

    def on_size_alloc(self, widget, alloc):
        self._maybe_ready(alloc)

    def on_focus_in(self, widget, event):
        self._maybe_ready()
        emit({"type": "focus_in"})
        return False

    def on_motion(self, widget, event):
        emit({
            "type": "motion",
            "x": round(event.x, 2),
            "y": round(event.y, 2),
            "state": int(event.state),
        })
        return False

    def on_button_press(self, widget, event):
        emit({
            "type": "button_press",
            "button": int(event.button),
            "event_type": event.type.value_nick,
            "x": round(event.x, 2),
            "y": round(event.y, 2),
            "state": int(event.state),
        })
        # Suppress TextView's right-click context menu / middle-click paste grab
        return event.button in (2, 3)

    def on_button_release(self, widget, event):
        emit({
            "type": "button_release",
            "button": int(event.button),
            "x": round(event.x, 2),
            "y": round(event.y, 2),
            "state": int(event.state),
        })
        return False

    def on_scroll(self, widget, event):
        ok, dx, dy = event.get_scroll_deltas()
        emit({
            "type": "scroll",
            "direction": event.direction.value_nick,
            "has_deltas": bool(ok),
            "dx": round(dx, 4),
            "dy": round(dy, 4),
            "state": int(event.state),
        })
        return False

    def on_key_press(self, widget, event):
        emit({
            "type": "key_press",
            "keyval": int(event.keyval),
            "keyname": Gdk.keyval_name(event.keyval) or "",
            "hw": int(event.hardware_keycode),
            "state": int(event.state),
        })
        return False

    def on_key_release(self, widget, event):
        emit({
            "type": "key_release",
            "keyval": int(event.keyval),
            "keyname": Gdk.keyval_name(event.keyval) or "",
            "hw": int(event.hardware_keycode),
            "state": int(event.state),
        })
        return False

    def on_text_changed(self, buf):
        start, end = buf.get_bounds()
        emit({"type": "text", "text": buf.get_text(start, end, True)})


win = TestWindow()
Gtk.main()
"""


class DaemonClient:
    """Thin helper driving `native/hypr-input --daemon` over stdio."""

    def __init__(self, env: dict[str, str]):
        self.proc = subprocess.Popen(
            [str(HYPR_INPUT_BIN), "--daemon"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            bufsize=1,
            env=env,
        )
        assert self.proc.stdout is not None
        assert self.proc.stdin is not None
        ready = self._readline_with_timeout(5.0)
        if ready != "READY":
            stderr = self.proc.stderr.read() if self.proc.stderr else ""
            raise RuntimeError(f"Daemon failed to start: got {ready!r}, stderr={stderr!r}")

    def _readline_with_timeout(self, timeout: float) -> str:
        assert self.proc.stdout is not None
        out: list[str] = []

        def reader() -> None:
            line = self.proc.stdout.readline()  # type: ignore[union-attr]
            out.append(line)

        t = threading.Thread(target=reader, daemon=True)
        t.start()
        t.join(timeout)
        if t.is_alive():
            raise TimeoutError(f"Timed out waiting for daemon line ({timeout}s)")
        return out[0].rstrip("\r\n") if out else ""

    def cmd(self, line: str, timeout: float = 5.0) -> str:
        assert self.proc.stdin is not None
        self.proc.stdin.write(line + "\n")
        self.proc.stdin.flush()
        return self._readline_with_timeout(timeout)

    def close(self) -> int:
        if self.proc.poll() is None:
            try:
                assert self.proc.stdin is not None
                if not self.proc.stdin.closed:
                    self.proc.stdin.write("QUIT\n")
                    self.proc.stdin.flush()
                    self.proc.stdin.close()
            except OSError:
                pass
            try:
                self.proc.wait(timeout=3.0)
            except subprocess.TimeoutExpired:
                self.proc.terminate()
                try:
                    self.proc.wait(timeout=2.0)
                except subprocess.TimeoutExpired:
                    self.proc.kill()
                    self.proc.wait(timeout=2.0)
        return self.proc.returncode if self.proc.returncode is not None else -1


class HeadlessSwayEnv:
    """Isolated headless sway + GTK3 test window fixture."""

    def __init__(self) -> None:
        self.tmpdir = Path(tempfile.mkdtemp(prefix="hypr-input-e2e-"))
        os.chmod(self.tmpdir, 0o700)
        self.sway_proc: subprocess.Popen[str] | None = None
        self.gtk_proc: subprocess.Popen[str] | None = None
        self.events: queue.Queue[dict[str, Any]] = queue.Queue()
        self.all_events: list[dict[str, Any]] = []
        self._reader_thread: threading.Thread | None = None
        self.env: dict[str, str] = {}

    def start(self) -> None:
        base_env = {
            k: v
            for k, v in os.environ.items()
            if k
            not in {
                "WAYLAND_DISPLAY",
                "DISPLAY",
                "HYPRLAND_INSTANCE_SIGNATURE",
                "SWAYSOCK",
                "I3SOCK",
                "XDG_CURRENT_DESKTOP",
            }
        }
        base_env.update(
            {
                "XDG_RUNTIME_DIR": str(self.tmpdir),
                "WLR_BACKENDS": "headless",
                "WLR_RENDERER": "pixman",
                "WLR_LIBINPUT_NO_DEVICES": "1",
                "XKB_DEFAULT_LAYOUT": "us",
                "NO_AT_BRIDGE": "1",
                "LANG": "C.UTF-8",
                "LC_ALL": "C.UTF-8",
            }
        )

        conf = self.tmpdir / "sway.conf"
        conf.write_text(
            "\n".join(
                [
                    "xwayland disable",
                    "output HEADLESS-1 resolution 1280x720 position 0 0",
                    "default_border none",
                    "default_floating_border none",
                    "seat * fallback true",
                    "for_window [title=\"hypr-input-test\"] fullscreen enable",
                ]
            )
            + "\n",
            encoding="utf-8",
        )

        self.sway_proc = subprocess.Popen(
            ["sway", "-c", str(conf)],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            env=base_env,
        )

        # Wait for sway's Wayland socket and IPC socket inside our private XDG_RUNTIME_DIR
        wayland_display = None
        sway_ipc = None
        deadline = time.monotonic() + 8.0
        while time.monotonic() < deadline:
            if self.sway_proc.poll() is not None:
                stderr = self.sway_proc.stderr.read() if self.sway_proc.stderr else ""
                raise RuntimeError(f"headless sway exited early: {stderr}")
            for entry in sorted(self.tmpdir.iterdir()):
                if entry.name.startswith("wayland-") and not entry.name.endswith(".lock"):
                    wayland_display = entry.name
                elif entry.name.startswith("sway-ipc.") and entry.name.endswith(".sock"):
                    sway_ipc = str(entry)
            if wayland_display and sway_ipc:
                break
            time.sleep(0.05)

        if not wayland_display or not sway_ipc:
            raise RuntimeError(
                f"Timed out waiting for headless sway sockets (wayland={wayland_display}, ipc={sway_ipc})"
            )

        self.env = dict(base_env)
        self.env["WAYLAND_DISPLAY"] = wayland_display
        self.env["SWAYSOCK"] = sway_ipc
        self.env["GDK_BACKEND"] = "wayland"

        script_path = self.tmpdir / "gtk_window.py"
        script_path.write_text(GTK_WINDOW_SCRIPT, encoding="utf-8")

        self.gtk_proc = subprocess.Popen(
            [sys.executable, "-u", str(script_path)],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            bufsize=1,
            env=self.env,
        )

        self._gtk_stderr: list[str] = []

        def _pump() -> None:
            assert self.gtk_proc is not None and self.gtk_proc.stdout is not None
            for raw in self.gtk_proc.stdout:
                raw = raw.strip()
                if not raw:
                    continue
                try:
                    ev = json.loads(raw)
                except json.JSONDecodeError:
                    continue
                self.all_events.append(ev)
                self.events.put(ev)

        def _pump_err() -> None:
            assert self.gtk_proc is not None and self.gtk_proc.stderr is not None
            for line in self.gtk_proc.stderr:
                self._gtk_stderr.append(line)

        self._reader_thread = threading.Thread(target=_pump, daemon=True)
        self._reader_thread.start()
        threading.Thread(target=_pump_err, daemon=True).start()

        # Wait for GTK window ready + focus_in
        try:
            ready_ev = self.wait_for(lambda e: e.get("type") == "ready", timeout=8.0)
        except TimeoutError as exc:
            gtk_rc = self.gtk_proc.poll()
            sway_rc = self.sway_proc.poll()
            raise RuntimeError(
                f"{exc}; gtk_rc={gtk_rc}, sway_rc={sway_rc}, gtk_stderr={''.join(self._gtk_stderr)!r}"
            ) from exc
        assert ready_ev["width"] == 1280 and ready_ev["height"] == 720, ready_ev
        try:
            self.wait_for(lambda e: e.get("type") == "focus_in", timeout=1.0)
        except TimeoutError:
            pass

    def drain(self) -> list[dict[str, Any]]:
        drained: list[dict[str, Any]] = []
        while True:
            try:
                drained.append(self.events.get_nowait())
            except queue.Empty:
                break
        return drained

    def wait_for(self, pred, timeout: float = 3.0) -> dict[str, Any]:
        deadline = time.monotonic() + timeout
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError(
                    f"Timed out waiting for matching GTK event; recent={self.all_events[-15:]}"
                )
            try:
                ev = self.events.get(timeout=min(remaining, 0.1))
            except queue.Empty:
                continue
            if pred(ev):
                return ev

    def collect_until(self, pred, timeout: float = 3.0) -> list[dict[str, Any]]:
        collected: list[dict[str, Any]] = []
        deadline = time.monotonic() + timeout
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError(
                    f"Timed out collecting GTK events; collected={collected}, recent={self.all_events[-15:]}"
                )
            try:
                ev = self.events.get(timeout=min(remaining, 0.1))
            except queue.Empty:
                continue
            collected.append(ev)
            if pred(collected):
                return collected

    def stop(self) -> None:
        for proc in (self.gtk_proc, self.sway_proc):
            if proc is not None and proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=3.0)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=2.0)
        shutil.rmtree(self.tmpdir, ignore_errors=True)


@pytest.fixture(scope="module")
def wayland_env():
    assert HYPR_INPUT_BIN.exists(), f"Missing built binary: {HYPR_INPUT_BIN}"
    env = HeadlessSwayEnv()
    try:
        env.start()
        yield env
    finally:
        env.stop()


@pytest.fixture(scope="module")
def daemon(wayland_env: HeadlessSwayEnv):
    client = DaemonClient(wayland_env.env)
    # Initial move + click to ensure pointer entered & TextView focused
    assert client.cmd("MOVE 640 360 1280 720") == "OK"
    assert client.cmd("CLICK left") == "OK"
    time.sleep(0.1)
    wayland_env.drain()
    try:
        yield client
    finally:
        client.close()


def test_ping_and_protocol_validation(daemon: DaemonClient):
    assert daemon.cmd("PING") == "OK"
    assert daemon.cmd("UNKNOWN_CMD").startswith("ERR ")
    assert daemon.cmd("MOVE 10 20").startswith("ERR ")
    assert daemon.cmd("MOVE -1 20 1280 720").startswith("ERR ")
    assert daemon.cmd("MOVE 10 20 0 720").startswith("ERR ")
    assert daemon.cmd("CLICK bogus").startswith("ERR ")
    assert daemon.cmd("CLICK left 4").startswith("ERR ")
    assert daemon.cmd("SCROLL 5 1").startswith("ERR ")
    assert daemon.cmd("KEY_DOWN NotARealKeySymName").startswith("ERR ")
    assert daemon.cmd("TYPE_ASCII 123").startswith("ERR ")  # odd hex length
    assert daemon.cmd("TYPE_ASCII zz").startswith("ERR ")  # bad hex
    # Non-ASCII UTF-8 bytes ("zażółć") must return ERR non-ascii
    non_ascii_hex = "zażółć".encode("utf-8").hex()
    assert daemon.cmd(f"TYPE_ASCII {non_ascii_hex}") == "ERR non-ascii"
    # Daemon must stay alive and responsive after validation errors
    assert daemon.cmd("PING") == "OK"


def test_move(wayland_env: HeadlessSwayEnv, daemon: DaemonClient):
    wayland_env.drain()
    assert daemon.cmd("MOVE 320 240 1280 720") == "OK"
    ev = wayland_env.wait_for(
        lambda e: e["type"] == "motion"
        and abs(e["x"] - 320) <= 2.0
        and abs(e["y"] - 240) <= 2.0
    )
    assert abs(ev["x"] - 320) <= 2.0
    assert abs(ev["y"] - 240) <= 2.0

    wayland_env.drain()
    assert daemon.cmd("MOVE 960 540 1280 720") == "OK"
    ev2 = wayland_env.wait_for(
        lambda e: e["type"] == "motion"
        and abs(e["x"] - 960) <= 2.0
        and abs(e["y"] - 540) <= 2.0
    )
    assert abs(ev2["x"] - 960) <= 2.0
    assert abs(ev2["y"] - 540) <= 2.0


def test_click_single_double_triple_and_buttons(wayland_env: HeadlessSwayEnv, daemon: DaemonClient):
    assert daemon.cmd("MOVE 500 300 1280 720") == "OK"
    time.sleep(0.05)

    # Single left click (named)
    wayland_env.drain()
    assert daemon.cmd("CLICK left") == "OK"
    ev_p = wayland_env.wait_for(lambda e: e["type"] == "button_press" and e["button"] == 1)
    assert ev_p["event_type"] == "button-press"
    wayland_env.wait_for(lambda e: e["type"] == "button_release" and e["button"] == 1)

    # Right click via hex code 0x111 (GDK button 3)
    wayland_env.drain()
    assert daemon.cmd("CLICK 0x111 1") == "OK"
    wayland_env.wait_for(lambda e: e["type"] == "button_press" and e["button"] == 3)
    wayland_env.wait_for(lambda e: e["type"] == "button_release" and e["button"] == 3)

    # Middle click (GDK button 2)
    wayland_env.drain()
    assert daemon.cmd("CLICK middle") == "OK"
    wayland_env.wait_for(lambda e: e["type"] == "button_press" and e["button"] == 2)
    wayland_env.wait_for(lambda e: e["type"] == "button_release" and e["button"] == 2)

    # Wait > double-click timeout before testing double click
    assert daemon.cmd("SLEEP 350") == "OK"

    # Double click
    wayland_env.drain()
    assert daemon.cmd("CLICK left 2") == "OK"
    collected = wayland_env.collect_until(
        lambda evs: sum(1 for e in evs if e["type"] == "button_release" and e["button"] == 1) >= 2
    )
    press_types = [e["event_type"] for e in collected if e["type"] == "button_press" and e["button"] == 1]
    assert "2button-press" in press_types, f"Expected double-click, got {press_types}"

    # Wait > double-click timeout before testing triple click
    assert daemon.cmd("SLEEP 350") == "OK"

    # Triple click
    wayland_env.drain()
    assert daemon.cmd("CLICK left 3") == "OK"
    collected = wayland_env.collect_until(
        lambda evs: sum(1 for e in evs if e["type"] == "button_release" and e["button"] == 1) >= 3
    )
    press_types = [e["event_type"] for e in collected if e["type"] == "button_press" and e["button"] == 1]
    assert "2button-press" in press_types, f"Expected 2button-press in triple click: {press_types}"
    assert "3button-press" in press_types, f"Expected 3button-press in triple click: {press_types}"


def test_drag(wayland_env: HeadlessSwayEnv, daemon: DaemonClient):
    assert daemon.cmd("MOVE 200 200 1280 720") == "OK"
    time.sleep(0.05)
    wayland_env.drain()

    assert daemon.cmd("BTN_DOWN left") == "OK"
    assert daemon.cmd("MOVE 400 300 1280 720") == "OK"
    assert daemon.cmd("MOVE 600 400 1280 720") == "OK"
    assert daemon.cmd("BTN_UP left") == "OK"

    collected = wayland_env.collect_until(
        lambda evs: any(e["type"] == "button_release" and e["button"] == 1 for e in evs)
    )
    presses = [e for e in collected if e["type"] == "button_press" and e["button"] == 1]
    releases = [e for e in collected if e["type"] == "button_release" and e["button"] == 1]
    drag_motions = [
        e for e in collected
        if e["type"] == "motion" and (e["state"] & GDK_BUTTON1_MASK)
    ]
    assert presses and abs(presses[0]["x"] - 200) <= 2.0 and abs(presses[0]["y"] - 200) <= 2.0
    assert drag_motions, f"Expected motion events with BUTTON1_MASK during drag; got {collected}"
    assert any(abs(m["x"] - 600) <= 2.0 and abs(m["y"] - 400) <= 2.0 for m in drag_motions)
    assert releases and abs(releases[-1]["x"] - 600) <= 2.0 and abs(releases[-1]["y"] - 400) <= 2.0


def test_scroll(wayland_env: HeadlessSwayEnv, daemon: DaemonClient):
    assert daemon.cmd("MOVE 640 360 1280 720") == "OK"
    time.sleep(0.05)

    # Vertical scroll down (+steps -> dy > 0 or direction == "down")
    wayland_env.drain()
    assert daemon.cmd("SCROLL 0 3") == "OK"
    ev_down = wayland_env.wait_for(
        lambda e: e["type"] == "scroll" and (e["dy"] > 0 or e["direction"] == "down")
    )
    assert ev_down["dy"] > 0 or ev_down["direction"] == "down"

    # Vertical scroll up (-steps -> dy < 0 or direction == "up")
    wayland_env.drain()
    assert daemon.cmd("SCROLL 0 -2") == "OK"
    ev_up = wayland_env.wait_for(
        lambda e: e["type"] == "scroll" and (e["dy"] < 0 or e["direction"] == "up")
    )
    assert ev_up["dy"] < 0 or ev_up["direction"] == "up"

    # Horizontal scroll right (+steps -> dx > 0 or direction == "right")
    wayland_env.drain()
    assert daemon.cmd("SCROLL 1 2") == "OK"
    ev_right = wayland_env.wait_for(
        lambda e: e["type"] == "scroll" and (e["dx"] > 0 or e["direction"] == "right")
    )
    assert ev_right["dx"] > 0 or ev_right["direction"] == "right"

    # Horizontal scroll left with explicit value120
    wayland_env.drain()
    assert daemon.cmd("SCROLL 1 -1 -120") == "OK"
    ev_left = wayland_env.wait_for(
        lambda e: e["type"] == "scroll" and (e["dx"] < 0 or e["direction"] == "left")
    )
    assert ev_left["dx"] < 0 or ev_left["direction"] == "left"


def test_atomic_ctrl_click(wayland_env: HeadlessSwayEnv, daemon: DaemonClient):
    assert daemon.cmd("MOVE 500 350 1280 720") == "OK"
    time.sleep(0.05)
    wayland_env.drain()

    # Hold Ctrl across pointer click on the SAME Wayland connection
    assert daemon.cmd("KEY_DOWN ctrl") == "OK"
    assert daemon.cmd("CLICK left") == "OK"
    assert daemon.cmd("KEY_UP ctrl") == "OK"

    collected = wayland_env.collect_until(
        lambda evs: any(
            e["type"] == "key_release" and e["keyname"] == "Control_L" for e in evs
        )
    )
    clicks = [e for e in collected if e["type"] == "button_press" and e["button"] == 1]
    assert clicks, f"No click received: {collected}"
    assert clicks[0]["state"] & GDK_CONTROL_MASK, f"Expected CONTROL_MASK on Ctrl+Click, got {clicks[0]}"

    # Subsequent plain click must NOT have Ctrl stuck
    wayland_env.drain()
    assert daemon.cmd("CLICK left") == "OK"
    plain_click = wayland_env.wait_for(lambda e: e["type"] == "button_press" and e["button"] == 1)
    assert not (plain_click["state"] & GDK_CONTROL_MASK), f"Ctrl stuck down! {plain_click}"


def test_key_tap_and_aliases(wayland_env: HeadlessSwayEnv, daemon: DaemonClient):
    # Chord: ctrl + shift + k
    wayland_env.drain()
    assert daemon.cmd("KEY_TAP ctrl shift k") == "OK"
    collected = wayland_env.collect_until(
        lambda evs: any(
            e["type"] == "key_release" and e["keyname"] == "Control_L" for e in evs
        )
    )
    k_presses = [
        e for e in collected
        if e["type"] == "key_press" and e["keyname"].lower() == "k"
    ]
    assert k_presses, f"No k key_press in chord: {collected}"
    assert k_presses[0]["state"] & GDK_CONTROL_MASK, k_presses[0]
    assert k_presses[0]["state"] & GDK_SHIFT_MASK, k_presses[0]

    # Verify shifted single-character KEY_TAP auto-applies Shift
    wayland_env.drain()
    assert daemon.cmd("KEY_TAP ?") == "OK"
    q_ev = wayland_env.wait_for(lambda e: e["type"] == "key_press" and e["keyname"] == "question")
    assert q_ev["state"] & GDK_SHIFT_MASK, q_ev
    wayland_env.wait_for(lambda e: e["type"] == "key_release" and e["keyname"] == "Shift_L")

    # Verify common aliases resolve to the exact expected XKB keynames
    alias_checks = [
        ("enter", "Return"),
        ("esc", "Escape"),
        ("backspace", "BackSpace"),
        ("tab", "Tab"),
        ("space", "space"),
        ("delete", "Delete"),
        ("insert", "Insert"),
        ("home", "Home"),
        ("end", "End"),
        ("pageup", "Page_Up"),
        ("pagedown", "Page_Down"),
        ("up", "Up"),
        ("down", "Down"),
        ("left", "Left"),
        ("right", "Right"),
        ("f1", "F1"),
        ("f12", "F12"),
        ("alt", "Alt_L"),
        ("super", "Super_L"),
    ]
    for alias, expected in alias_checks:
        wayland_env.drain()
        assert daemon.cmd(f"KEY_TAP {alias}") == "OK"
        ev = wayland_env.wait_for(
            lambda e, exp=expected: e["type"] == "key_press" and e["keyname"] == exp
        )
        assert ev["keyname"] == expected
        wayland_env.wait_for(
            lambda e, exp=expected: e["type"] == "key_release" and e["keyname"] == exp
        )


def test_key_tap_uppercase_in_modifier_chords(
    wayland_env: HeadlessSwayEnv, daemon: DaemonClient
):
    # Non-Shift modifier + uppercase ASCII letter must NOT inject Shift_L
    for cmd, expected_key, mod_mask, release_mod in [
        ("KEY_TAP ctrl T", "t", GDK_CONTROL_MASK, "Control_L"),
        ("KEY_TAP ctrl C", "c", GDK_CONTROL_MASK, "Control_L"),
        ("KEY_TAP alt F", "f", GDK_MOD1_MASK, "Alt_L"),
    ]:
        wayland_env.drain()
        assert daemon.cmd(cmd) == "OK"
        collected = wayland_env.collect_until(
            lambda evs, rel=release_mod: any(
                e["type"] == "key_release" and e["keyname"] == rel for e in evs
            )
        )
        presses = [
            e
            for e in collected
            if e["type"] == "key_press" and e["keyname"].lower() == expected_key
        ]
        assert presses, f"No {expected_key!r} key_press for {cmd!r}: {collected}"
        assert presses[0]["keyname"] == expected_key, (
            f"Expected lowercase {expected_key!r} for {cmd!r}, got {presses[0]}"
        )
        assert presses[0]["state"] & mod_mask, (
            f"Expected modifier mask {mod_mask:#x} for {cmd!r}, got {presses[0]}"
        )
        assert not (presses[0]["state"] & GDK_SHIFT_MASK), (
            f"Unexpected SHIFT_MASK on {cmd!r}: {presses[0]}"
        )
        assert not any(
            e["type"] == "key_press" and e["keyname"] in ("Shift_L", "Shift_R")
            for e in collected
        ), f"Unexpected Shift key press injected for {cmd!r}: {collected}"

    # Explicit ctrl + shift + T MUST send Ctrl+Shift+T WITH SHIFT_MASK
    wayland_env.drain()
    assert daemon.cmd("KEY_TAP ctrl shift T") == "OK"
    collected = wayland_env.collect_until(
        lambda evs: any(
            e["type"] == "key_release" and e["keyname"] == "Control_L" for e in evs
        )
    )
    t_presses = [
        e for e in collected if e["type"] == "key_press" and e["keyname"] == "T"
    ]
    assert t_presses, f"No uppercase 'T' key_press for ctrl shift T: {collected}"
    assert t_presses[0]["state"] & GDK_CONTROL_MASK, t_presses[0]
    assert t_presses[0]["state"] & GDK_SHIFT_MASK, t_presses[0]

    # Standalone KEY_TAP T MUST still send uppercase T WITH SHIFT_MASK
    wayland_env.drain()
    assert daemon.cmd("KEY_TAP T") == "OK"
    collected = wayland_env.collect_until(
        lambda evs: any(
            e["type"] == "key_release" and e["keyname"] == "Shift_L" for e in evs
        )
    )
    standalone_t = [
        e for e in collected if e["type"] == "key_press" and e["keyname"] == "T"
    ]
    assert standalone_t, f"No uppercase 'T' key_press for standalone KEY_TAP T: {collected}"
    assert standalone_t[0]["state"] & GDK_SHIFT_MASK, standalone_t[0]


def test_type_ascii(wayland_env: HeadlessSwayEnv, daemon: DaemonClient):
    # Select all & delete existing text in the GTK TextView first
    assert daemon.cmd("KEY_TAP ctrl a") == "OK"
    assert daemon.cmd("KEY_TAP backspace") == "OK"
    time.sleep(0.05)
    wayland_env.drain()

    sample = "Hello, World! 0123456789 _+-=[]{}|;:'\",.<>?/`~@#$%^&*()\tTab\nLine2"
    assert daemon.cmd(f"TYPE_ASCII {sample.encode('ascii').hex()}") == "OK"

    ev = wayland_env.wait_for(
        lambda e: e["type"] == "text" and e["text"] == sample,
        timeout=5.0,
    )
    assert ev["text"] == sample


def test_release_all(wayland_env: HeadlessSwayEnv, daemon: DaemonClient):
    wayland_env.drain()
    assert daemon.cmd("KEY_DOWN ctrl") == "OK"
    assert daemon.cmd("KEY_DOWN shift") == "OK"
    assert daemon.cmd("BTN_DOWN left") == "OK"
    wayland_env.wait_for(lambda e: e["type"] == "button_press" and e["button"] == 1)

    wayland_env.drain()
    assert daemon.cmd("RELEASE_ALL") == "OK"
    collected = wayland_env.collect_until(
        lambda evs: (
            any(e["type"] == "button_release" and e["button"] == 1 for e in evs)
            and any(e["type"] == "key_release" and e["keyname"] == "Shift_L" for e in evs)
            and any(e["type"] == "key_release" and e["keyname"] == "Control_L" for e in evs)
        )
    )
    assert any(e["type"] == "button_release" and e["button"] == 1 for e in collected)

    # Confirm no modifiers remain stuck
    wayland_env.drain()
    assert daemon.cmd("KEY_TAP x") == "OK"
    ev = wayland_env.wait_for(lambda e: e["type"] == "key_press" and e["keyname"] == "x")
    assert not (ev["state"] & (GDK_CONTROL_MASK | GDK_SHIFT_MASK | GDK_MOD1_MASK)), ev


def test_cleanup_on_eof_and_sigterm(wayland_env: HeadlessSwayEnv):
    # 1. EOF while holding keys and mouse button -> must release all before disconnect
    d1 = DaemonClient(wayland_env.env)
    assert d1.cmd("MOVE 640 360 1280 720") == "OK"
    assert d1.cmd("KEY_DOWN alt") == "OK"
    assert d1.cmd("BTN_DOWN left") == "OK"
    wayland_env.wait_for(lambda e: e["type"] == "button_press" and e["button"] == 1)
    wayland_env.drain()

    assert d1.proc.stdin is not None
    d1.proc.stdin.close()
    assert d1.proc.wait(timeout=3.0) == 0

    wayland_env.collect_until(
        lambda evs: (
            any(e["type"] == "button_release" and e["button"] == 1 for e in evs)
            and any(e["type"] == "key_release" and e["keyname"] == "Alt_L" for e in evs)
        )
    )

    # 2. SIGTERM while holding Ctrl + left button -> must release all before disconnect
    d2 = DaemonClient(wayland_env.env)
    assert d2.cmd("MOVE 640 360 1280 720") == "OK"
    assert d2.cmd("KEY_DOWN ctrl") == "OK"
    assert d2.cmd("BTN_DOWN left") == "OK"
    wayland_env.wait_for(lambda e: e["type"] == "button_press" and e["button"] == 1)
    wayland_env.drain()

    d2.proc.send_signal(signal.SIGTERM)
    d2.proc.wait(timeout=3.0)

    wayland_env.collect_until(
        lambda evs: (
            any(e["type"] == "button_release" and e["button"] == 1 for e in evs)
            and any(e["type"] == "key_release" and e["keyname"] == "Control_L" for e in evs)
        )
    )


def test_sigterm_interrupts_idle_and_busy_daemon(wayland_env: HeadlessSwayEnv):
    # 1. Idle daemon blocked on stdin with held keys + button: SIGTERM exits
    #    promptly and runs release_all_inputs().
    d_idle = DaemonClient(wayland_env.env)
    try:
        assert d_idle.cmd("MOVE 640 360 1280 720") == "OK"
        assert d_idle.cmd("KEY_DOWN ctrl") == "OK"
        assert d_idle.cmd("KEY_DOWN shift") == "OK"
        assert d_idle.cmd("BTN_DOWN left") == "OK"
        wayland_env.wait_for(lambda e: e["type"] == "button_press" and e["button"] == 1)
        wayland_env.drain()

        # Let daemon settle into idle poll() wait on stdin
        time.sleep(0.1)
        t0 = time.monotonic()
        d_idle.proc.send_signal(signal.SIGTERM)
        rc = d_idle.proc.wait(timeout=2.0)
        elapsed = time.monotonic() - t0
        assert rc == 0, f"Expected clean exit 0 on SIGTERM, got {rc}"
        assert elapsed < 1.0, f"Idle daemon took too long to exit on SIGTERM: {elapsed:.3f}s"

        wayland_env.collect_until(
            lambda evs: (
                any(e["type"] == "button_release" and e["button"] == 1 for e in evs)
                and any(e["type"] == "key_release" and e["keyname"] == "Shift_L" for e in evs)
                and any(e["type"] == "key_release" and e["keyname"] == "Control_L" for e in evs)
            )
        )
    finally:
        d_idle.close()

    # 2. Rapid SIGTERM right after command reply (targets the former lost-wakeup
    #    window between loop check and blocking stdin read) must never hang.
    for _ in range(10):
        d_race = DaemonClient(wayland_env.env)
        try:
            assert d_race.cmd("KEY_DOWN alt") == "OK"
            wayland_env.drain()
            t0 = time.monotonic()
            d_race.proc.send_signal(signal.SIGTERM)
            rc = d_race.proc.wait(timeout=2.0)
            elapsed = time.monotonic() - t0
            assert rc == 0, f"Expected clean exit 0 on rapid SIGTERM, got {rc}"
            assert elapsed < 1.0, f"Rapid SIGTERM hung/delayed: {elapsed:.3f}s"
            wayland_env.wait_for(
                lambda e: e["type"] == "key_release" and e["keyname"] == "Alt_L"
            )
        finally:
            d_race.close()

    # 3. SIGTERM interrupts an in-progress SLEEP and still releases held inputs.
    d_sleep = DaemonClient(wayland_env.env)
    try:
        assert d_sleep.cmd("KEY_DOWN ctrl") == "OK"
        wayland_env.drain()
        assert d_sleep.proc.stdin is not None
        d_sleep.proc.stdin.write("SLEEP 10000\n")
        d_sleep.proc.stdin.flush()
        time.sleep(0.05)

        t0 = time.monotonic()
        d_sleep.proc.send_signal(signal.SIGTERM)
        rc = d_sleep.proc.wait(timeout=2.0)
        elapsed = time.monotonic() - t0
        assert rc == 0, f"Expected clean exit 0 on SIGTERM during SLEEP, got {rc}"
        assert elapsed < 1.0, f"SIGTERM did not interrupt SLEEP promptly: {elapsed:.3f}s"
        wayland_env.wait_for(
            lambda e: e["type"] == "key_release" and e["keyname"] == "Control_L"
        )
    finally:
        d_sleep.close()

    # 4. Pipelined commands in a single write must not stall in poll(), and
    #    SIGINT exits an idle daemon cleanly.
    d_pipe = DaemonClient(wayland_env.env)
    try:
        assert d_pipe.proc.stdin is not None
        d_pipe.proc.stdin.write("PING\nPING\n")
        d_pipe.proc.stdin.flush()
        assert d_pipe._readline_with_timeout(2.0) == "OK"
        assert d_pipe._readline_with_timeout(2.0) == "OK"

        time.sleep(0.05)
        t0 = time.monotonic()
        d_pipe.proc.send_signal(signal.SIGINT)
        rc = d_pipe.proc.wait(timeout=2.0)
        elapsed = time.monotonic() - t0
        assert rc == 0, f"Expected clean exit 0 on SIGINT, got {rc}"
        assert elapsed < 1.0, f"Idle daemon took too long to exit on SIGINT: {elapsed:.3f}s"
    finally:
        d_pipe.close()


def test_oneshot_cli_and_display_error(wayland_env: HeadlessSwayEnv):
    wayland_env.drain()
    res = subprocess.run(
        [
            str(HYPR_INPUT_BIN),
            "move",
            "450",
            "250",
            "1280",
            "720",
            "click",
            "left",
            "key_tap",
            "f5",
            "--",
            "key_tap",
            "ctrl",
            "T",
            "--",
            "ping",
        ],
        env=wayland_env.env,
        capture_output=True,
        text=True,
        timeout=5.0,
    )
    assert res.returncode == 0, res.stderr
    collected = wayland_env.collect_until(
        lambda evs: (
            any(e["type"] == "button_press" and e["button"] == 1 for e in evs)
            and any(e["type"] == "key_press" and e["keyname"] == "F5" for e in evs)
            and any(e["type"] == "key_press" and e["keyname"] == "t" for e in evs)
        )
    )
    t_press = next(e for e in collected if e["type"] == "key_press" and e["keyname"] == "t")
    assert t_press["state"] & GDK_CONTROL_MASK
    assert not (t_press["state"] & GDK_SHIFT_MASK)

    # Invalid one-shot argument returns usage error code 2
    bad_arg = subprocess.run(
        [str(HYPR_INPUT_BIN), "click", "bogus"],
        env=wayland_env.env,
        capture_output=True,
        text=True,
        timeout=5.0,
    )
    assert bad_arg.returncode == 2
    assert "invalid button" in bad_arg.stderr.lower()

    # Bogus Wayland display must exit nonzero cleanly
    bad_env = dict(wayland_env.env)
    bad_env["WAYLAND_DISPLAY"] = "wayland-does-not-exist-999"
    bad = subprocess.run(
        [str(HYPR_INPUT_BIN), "--daemon"],
        env=bad_env,
        capture_output=True,
        text=True,
        timeout=5.0,
    )
    assert bad.returncode != 0
    assert "cannot connect" in bad.stderr.lower()
