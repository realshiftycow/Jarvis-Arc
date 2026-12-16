#!/usr/bin/env python3
"""Always-on click-through Wayland layer-shell status toast for Skydive.

Run with system `/usr/bin/python3` (uses PyGObject GTK3 + gtk-layer-shell).
Reads newline-delimited JSON state updates from stdin and exits automatically on EOF.

Message schema:
  {"state": "connecting|listening|hearing|thinking|acting|guardian|stopped",
   "action": "Press F3",
   "cmds": 42,
   "level": 0.0..1.0}
"""

from __future__ import annotations

import json
import math
import os
import signal
import sys
import time
from typing import Any

import cairo
import gi

gi.require_version("Gtk", "3.0")
gi.require_version("Gdk", "3.0")
gi.require_version("GtkLayerShell", "0.1")
from gi.repository import Gdk, GLib, Gtk, GtkLayerShell, Pango  # noqa: E402

NAMESPACE = "skydive-toast"
THINKING_IDLE_TIMEOUT_S = 8.0
TICK_MS = 100

STATE_STYLE: dict[str, tuple[str, tuple[float, float, float], bool]] = {
    # state -> (label, RGB 0..1, pulses)
    "connecting": ("CONNECTING", (0.58, 0.64, 0.72), True),
    "listening": ("LISTENING", (0.20, 0.83, 0.60), False),
    "hearing": ("HEARING", (0.22, 0.74, 0.97), True),
    "thinking": ("THINKING", (0.98, 0.75, 0.14), True),
    "acting": ("ACTING", (0.38, 0.65, 0.98), False),
    "guardian": ("GUARDIAN", (0.75, 0.52, 0.99), True),
    "stopped": ("STOPPED", (0.97, 0.44, 0.44), False),
}

CSS = b"""
window {
    background-color: transparent;
}
#pill {
    background-color: rgba(20, 20, 30, 0.90);
    border-radius: 18px;
    border: 1.5px solid rgba(148, 163, 184, 0.45);
    padding: 9px 18px;
}
#pill.connecting { border-color: rgba(148, 163, 184, 0.55); }
#pill.listening  { border-color: rgba(52, 211, 153, 0.45); }
#pill.hearing    { border-color: rgba(56, 189, 248, 0.85); }
#pill.thinking   { border-color: rgba(251, 191, 36, 0.85); }
#pill.acting     { border-color: rgba(96, 165, 250, 0.85); }
#pill.guardian   { border-color: rgba(192, 132, 252, 0.90); }
#pill.stopped    { border-color: rgba(248, 113, 113, 0.70); }

#state-label {
    font-family: monospace;
    font-size: 15px;
    font-weight: 700;
    letter-spacing: 0.5px;
}
#state-label.connecting { color: #94a3b8; }
#state-label.listening  { color: #34d399; }
#state-label.hearing    { color: #38bdf8; }
#state-label.thinking   { color: #fbbf24; }
#state-label.acting     { color: #60a5fa; }
#state-label.guardian   { color: #c084fc; }
#state-label.stopped    { color: #f87171; }

#sep {
    color: rgba(148, 163, 184, 0.35);
    font-family: monospace;
    font-size: 15px;
}
#action-label {
    font-family: monospace;
    font-size: 15px;
    color: #f1f5f9;
}
#action-label.muted {
    color: #94a3b8;
}
#count-label {
    font-family: monospace;
    font-size: 13px;
    color: #64748b;
}
"""


class SkydiveToastWindow(Gtk.Window):
    def __init__(self) -> None:
        super().__init__(type=Gtk.WindowType.TOPLEVEL)
        self._state = "connecting"
        self._state_since = time.monotonic()
        self._action = "Connecting..."
        self._cmds = 0
        self._level = 0.0
        self._stdin_buf = b""

        self.set_app_paintable(True)
        self.set_decorated(False)
        self.set_resizable(False)
        screen = self.get_screen()
        visual = screen.get_rgba_visual()
        if visual is not None:
            self.set_visual(visual)

        GtkLayerShell.init_for_window(self)
        GtkLayerShell.set_namespace(self, NAMESPACE)
        GtkLayerShell.set_layer(self, GtkLayerShell.Layer.OVERLAY)
        GtkLayerShell.set_keyboard_mode(self, GtkLayerShell.KeyboardMode.NONE)
        GtkLayerShell.set_exclusive_zone(self, -1)
        GtkLayerShell.set_anchor(self, GtkLayerShell.Edge.TOP, True)
        GtkLayerShell.set_margin(self, GtkLayerShell.Edge.TOP, 16)

        provider = Gtk.CssProvider()
        provider.load_from_data(CSS)
        Gtk.StyleContext.add_provider_for_screen(
            screen, provider, Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION
        )

        self._pill = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=10)
        self._pill.set_name("pill")
        self._pill.set_valign(Gtk.Align.CENTER)

        self._dot = Gtk.DrawingArea()
        self._dot.set_size_request(14, 14)
        self._dot.set_valign(Gtk.Align.CENTER)
        self._dot.connect("draw", self._on_draw_dot)

        self._state_lbl = Gtk.Label()
        self._state_lbl.set_name("state-label")
        self._state_lbl.set_width_chars(14)
        self._state_lbl.set_xalign(0.0)

        sep = Gtk.Label(label="|")
        sep.set_name("sep")

        self._action_lbl = Gtk.Label()
        self._action_lbl.set_name("action-label")
        self._action_lbl.set_ellipsize(Pango.EllipsizeMode.END)
        self._action_lbl.set_max_width_chars(46)
        self._action_lbl.set_width_chars(28)
        self._action_lbl.set_xalign(0.0)

        self._count_lbl = Gtk.Label()
        self._count_lbl.set_name("count-label")
        self._count_lbl.set_xalign(1.0)

        self._pill.pack_start(self._dot, False, False, 0)
        self._pill.pack_start(self._state_lbl, False, False, 0)
        self._pill.pack_start(sep, False, False, 0)
        self._pill.pack_start(self._action_lbl, True, True, 0)
        self._pill.pack_end(self._count_lbl, False, False, 0)
        self.add(self._pill)

        self.connect("realize", self._make_click_through)
        self.connect("size-allocate", self._make_click_through)
        self._apply_classes("connecting")
        self._refresh_labels()

    def _make_click_through(self, *_args: Any) -> None:
        self.input_shape_combine_region(cairo.Region())

    def _apply_classes(self, state: str) -> None:
        for widget in (self._pill, self._state_lbl):
            ctx = widget.get_style_context()
            for name in STATE_STYLE:
                ctx.remove_class(name)
            ctx.add_class(state)
        act_ctx = self._action_lbl.get_style_context()
        if state in ("listening", "connecting"):
            act_ctx.add_class("muted")
        else:
            act_ctx.remove_class("muted")

    def _on_draw_dot(self, widget: Gtk.DrawingArea, cr: cairo.Context) -> bool:
        _, (r, g, b), pulses = STATE_STYLE.get(self._state, STATE_STYLE["listening"])
        w = widget.get_allocated_width()
        h = widget.get_allocated_height()
        cx, cy = w / 2.0, h / 2.0
        now = time.monotonic()
        if self._state == "hearing":
            scale = 0.72 + 0.28 * min(1.0, max(0.0, self._level * 4.0))
            alpha = 0.85 + 0.15 * scale
        elif pulses:
            wave = 0.5 + 0.5 * math.sin(now * 6.0)
            scale = 0.72 + 0.28 * wave
            alpha = 0.45 + 0.55 * wave
        else:
            scale = 0.85
            alpha = 0.95
        radius = min(cx, cy) * scale
        cr.set_source_rgba(r, g, b, alpha)
        cr.arc(cx, cy, radius, 0.0, 2.0 * math.pi)
        cr.fill()
        return False

    def _refresh_labels(self) -> None:
        label, _, _ = STATE_STYLE.get(self._state, STATE_STYLE["listening"])
        elapsed = time.monotonic() - self._state_since
        if self._state in ("thinking", "guardian"):
            self._state_lbl.set_text(f"{label} {elapsed:4.1f}s")
        else:
            self._state_lbl.set_text(label)
        self._action_lbl.set_text(self._action)
        self._count_lbl.set_text(f"#{self._cmds}" if self._cmds > 0 else "")

    def apply_update(self, msg: dict[str, Any]) -> None:
        new_state = str(msg.get("state") or self._state).lower()
        if new_state not in STATE_STYLE:
            new_state = self._state
        reset_timer = bool(msg.get("reset_timer", False))
        if new_state != self._state or reset_timer:
            self._state = new_state
            self._state_since = time.monotonic()
            self._apply_classes(new_state)
        if "action" in msg and msg["action"] is not None:
            self._action = str(msg["action"]).replace("\n", " ").strip() or self._action
        if "cmds" in msg and msg["cmds"] is not None:
            self._cmds = int(msg["cmds"])
        if "level" in msg and msg["level"] is not None:
            self._level = float(msg["level"])
        self._refresh_labels()
        self._dot.queue_draw()

    def on_tick(self) -> bool:
        if self._state == "thinking":
            elapsed = time.monotonic() - self._state_since
            if elapsed >= THINKING_IDLE_TIMEOUT_S:
                self._state = "listening"
                self._state_since = time.monotonic()
                self._apply_classes("listening")
        self._refresh_labels()
        self._dot.queue_draw()
        return True

    def on_stdin(self, fd: int, condition: GLib.IOCondition) -> bool:
        if condition & GLib.IO_IN:
            try:
                chunk = os.read(fd, 65536)
            except BlockingIOError:
                return True
            except OSError:
                Gtk.main_quit()
                return False
            if not chunk:
                Gtk.main_quit()
                return False
            self._stdin_buf += chunk
            while b"\n" in self._stdin_buf:
                line, self._stdin_buf = self._stdin_buf.split(b"\n", 1)
                text = line.decode("utf-8", errors="replace").strip()
                if not text:
                    continue
                try:
                    msg = json.loads(text)
                except json.JSONDecodeError:
                    continue
                if isinstance(msg, dict):
                    self.apply_update(msg)
        if condition & (GLib.IO_HUP | GLib.IO_ERR):
            Gtk.main_quit()
            return False
        return True


def main() -> None:
    if not GtkLayerShell.is_supported():
        sys.stderr.write("skydive-toast: gtk-layer-shell is not supported in this session\n")
        sys.exit(1)

    win = SkydiveToastWindow()
    win.show_all()

    GLib.unix_signal_add(GLib.PRIORITY_DEFAULT, signal.SIGINT, Gtk.main_quit)
    GLib.unix_signal_add(GLib.PRIORITY_DEFAULT, signal.SIGTERM, Gtk.main_quit)
    GLib.timeout_add(TICK_MS, win.on_tick)

    fd = sys.stdin.fileno()
    os.set_blocking(fd, False)
    GLib.io_add_watch(
        fd,
        GLib.IO_IN | GLib.IO_HUP | GLib.IO_ERR,
        win.on_stdin,
    )
    Gtk.main()


if __name__ == "__main__":
    main()
