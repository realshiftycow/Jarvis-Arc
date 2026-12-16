"""Persistent Wayland input daemon client and sequential batch executor."""

from __future__ import annotations

import atexit
import math
import os
import select
import subprocess
import threading
import time
import weakref
from contextlib import contextmanager
from pathlib import Path
from typing import Any, Iterator, Mapping, Sequence

from .clipboard import ClipboardSnapshot, clipboard_restore, clipboard_set, clipboard_snapshot
from .coords import CoordSpace

AUTO_KEYBOARD_MAX_LEN = 120
TYPE_ASCII_CHUNK_BYTES = 256
MAX_WAIT_MS = 10000
MAX_SCROLL_STEPS = 100
DEFAULT_REPLY_TIMEOUT_S = 15.0
DEFAULT_READY_TIMEOUT_S = 5.0
DEFAULT_POST_READY_SETTLE_S = 0.08
CLIPBOARD_PRE_PASTE_MS = 40
CLIPBOARD_POST_PASTE_MS = 120

_BUTTON_MAP: dict[str, str] = {
    "left": "left",
    "0x110": "left",
    "272": "left",
    "right": "right",
    "0x111": "right",
    "273": "right",
    "middle": "middle",
    "0x112": "middle",
    "274": "middle",
}

_CLICK_COUNTS: dict[str, int] = {
    "double_click": 2,
    "triple_click": 3,
}

_NON_SHIFT_MODIFIERS: frozenset[str] = frozenset(
    {"ctrl", "Control_R", "alt", "Alt_R", "super", "Super_R"}
)
_SHIFT_MODIFIERS: frozenset[str] = frozenset({"shift", "Shift_R"})

_KEY_ALIASES: dict[str, str] = {
    "ctrl": "ctrl",
    "control": "ctrl",
    "control_l": "ctrl",
    "lctrl": "ctrl",
    "rctrl": "Control_R",
    "control_r": "Control_R",
    "shift": "shift",
    "shift_l": "shift",
    "lshift": "shift",
    "rshift": "Shift_R",
    "shift_r": "Shift_R",
    "alt": "alt",
    "alt_l": "alt",
    "lalt": "alt",
    "mod1": "alt",
    "option": "alt",
    "ralt": "Alt_R",
    "alt_r": "Alt_R",
    "super": "super",
    "super_l": "super",
    "logo": "super",
    "meta": "super",
    "win": "super",
    "cmd": "super",
    "command": "super",
    "mod4": "super",
    "super_r": "Super_R",
    "enter": "Return",
    "return": "Return",
    "cr": "Return",
    "esc": "Escape",
    "escape": "Escape",
    "bs": "BackSpace",
    "backspace": "BackSpace",
    "tab": "Tab",
    "space": "space",
    "del": "Delete",
    "delete": "Delete",
    "ins": "Insert",
    "insert": "Insert",
    "home": "Home",
    "end": "End",
    "pgup": "Page_Up",
    "pageup": "Page_Up",
    "page_up": "Page_Up",
    "prior": "Page_Up",
    "pgdn": "Page_Down",
    "pgdown": "Page_Down",
    "pagedown": "Page_Down",
    "page_down": "Page_Down",
    "next": "Page_Down",
    "up": "Up",
    "arrowup": "Up",
    "down": "Down",
    "arrowdown": "Down",
    "left": "Left",
    "arrowleft": "Left",
    "right": "Right",
    "arrowright": "Right",
    **{f"f{i}": f"F{i}" for i in range(1, 13)},
}

_TERMINAL_CLASSES: frozenset[str] = frozenset(
    {
        "kitty",
        "foot",
        "footclient",
        "alacritty",
        "wezterm",
        "org.wezfurlong.wezterm",
        "ghostty",
        "com.mitchellh.ghostty",
        "gnome-terminal",
        "gnome-terminal-server",
        "org.gnome.terminal",
        "konsole",
        "org.kde.konsole",
        "st",
        "st-256color",
        "xterm",
        "uxterm",
        "urxvt",
        "terminator",
        "tilix",
        "rio",
        "xfce4-terminal",
        "lxterminal",
        "sakura",
        "hyper",
        "tabby",
    }
)


class InputError(RuntimeError):
    """Raised when the native input daemon fails or rejects a command."""


def _normalize_button(button: str | int | None) -> str:
    if button is None:
        return "left"
    key = str(button).strip().lower()
    mapped = _BUTTON_MAP.get(key)
    if mapped is None:
        raise ValueError(f"Unsupported mouse button {button!r}; expected left, right, or middle")
    return mapped


def _normalize_key(key: str) -> str:
    if not isinstance(key, str):
        raise ValueError(f"Key must be a string, got {type(key).__name__}")
    if key == " ":
        return "space"
    stripped = key.strip()
    if not stripped:
        raise ValueError("Key name must not be empty")
    if any(ch in stripped for ch in (" ", "\t", "\r", "\n")):
        raise ValueError(f"Invalid key name containing whitespace: {key!r}")
    return _KEY_ALIASES.get(stripped.lower(), stripped)


def _expand_keys(keys: str | Sequence[str]) -> list[str]:
    if isinstance(keys, str):
        raw_items = [keys]
    else:
        raw_items = list(keys)
    expanded: list[str] = []
    for item in raw_items:
        if not isinstance(item, str):
            raise ValueError(f"Key entry must be a string, got {type(item).__name__}")
        if len(item) > 1 and "+" in item:
            for part in item.split("+"):
                expanded.append(_normalize_key(part))
        else:
            expanded.append(_normalize_key(item))
    if not expanded:
        raise ValueError("keypress requires at least one key")

    # Avoid unintended Shift_L injection on chords like ["ctrl", "T"] / "Ctrl+C":
    # lowercase single uppercase ASCII letters when paired with a non-Shift modifier
    # and no explicit Shift modifier is present (matches native/hypr-input.c KEY_TAP).
    has_non_shift_mod = any(k in _NON_SHIFT_MODIFIERS for k in expanded)
    has_shift_mod = any(k in _SHIFT_MODIFIERS for k in expanded)
    if has_non_shift_mod and not has_shift_mod:
        expanded = [
            k.lower() if (len(k) == 1 and "A" <= k <= "Z") else k
            for k in expanded
        ]
    return expanded


def _is_printable_ascii_line(text: str) -> bool:
    return all(0x20 <= ord(ch) <= 0x7E for ch in text)


def _is_daemon_ascii(text: str) -> bool:
    return all((0x20 <= ord(ch) <= 0x7E) or ch in ("\t", "\n") for ch in text)


def _delta_to_steps(delta: float) -> int:
    if delta == 0:
        return 0
    mag = max(1, min(MAX_SCROLL_STEPS, round(abs(delta) / 100.0)))
    return mag if delta > 0 else -mag


def _extract_point(pt: Any) -> tuple[float, float]:
    if isinstance(pt, Mapping):
        if "x" not in pt or "y" not in pt:
            raise ValueError(f"Point mapping missing x/y: {pt!r}")
        return (float(pt["x"]), float(pt["y"]))
    if isinstance(pt, (list, tuple)) and len(pt) == 2:
        return (float(pt[0]), float(pt[1]))
    raise ValueError(f"Invalid path point {pt!r}; expected {{'x': .., 'y': ..}}")


def _cleanup_client_ref(ref: weakref.ReferenceType[InputClient]) -> None:
    client = ref()
    if client is not None:
        client.close()


class InputClient:
    """Thread-safe client managing a persistent `native/hypr-input --daemon` process."""

    def __init__(
        self,
        ipc: Any,
        binary_path: Path | None = None,
        *,
        reply_timeout: float = DEFAULT_REPLY_TIMEOUT_S,
        ready_timeout: float = DEFAULT_READY_TIMEOUT_S,
        post_ready_settle: float = DEFAULT_POST_READY_SETTLE_S,
    ) -> None:
        self.ipc = ipc
        if binary_path is not None:
            self.binary_path = Path(binary_path)
        elif os.environ.get("HYPR_CUA_INPUT_BIN"):
            self.binary_path = Path(os.environ["HYPR_CUA_INPUT_BIN"])
        else:
            self.binary_path = Path(__file__).resolve().parents[2] / "native" / "hypr-input"

        self.reply_timeout = reply_timeout
        self.ready_timeout = ready_timeout
        self.post_ready_settle = max(0.0, float(post_ready_settle))
        self._lock = threading.RLock()
        self._proc: subprocess.Popen[str] | None = None
        self._sent_since_reset = False
        self._held_keys: set[str] = set()
        self._held_buttons: set[str] = set()
        self._op_depth = 0
        self._op_dispatched = 0

        atexit.register(_cleanup_client_ref, weakref.ref(self))

    @contextmanager
    def _operation(self) -> Iterator[None]:
        """Serialize a full multi-step operation under self._lock and track dispatch count."""
        with self._lock:
            prev_depth = self._op_depth
            if prev_depth == 0:
                self._op_dispatched = 0
            self._op_depth = prev_depth + 1
            try:
                yield
            finally:
                self._op_depth = prev_depth
                if prev_depth == 0:
                    self._op_dispatched = 0

    def _has_held_inputs_locked(self) -> bool:
        return bool(self._held_keys or self._held_buttons)

    def _update_held_state_locked(self, cmd: str) -> None:
        parts = cmd.split()
        if not parts:
            return
        op = parts[0]
        if op == "KEY_DOWN" and len(parts) >= 2:
            self._held_keys.add(parts[1])
        elif op == "KEY_UP" and len(parts) >= 2:
            self._held_keys.discard(parts[1])
        elif op == "BTN_DOWN" and len(parts) >= 2:
            self._held_buttons.add(parts[1])
        elif op == "BTN_UP" and len(parts) >= 2:
            self._held_buttons.discard(parts[1])
        elif op == "RELEASE_ALL":
            self._held_keys.clear()
            self._held_buttons.clear()

    def _readline_timeout(self, proc: subprocess.Popen[str], timeout: float) -> str:
        assert proc.stdout is not None
        fd = proc.stdout.fileno()
        ready, _, _ = select.select([fd], [], [], timeout)
        if not ready:
            raise InputError(f"Timed out waiting for hypr-input response after {timeout:.1f}s")
        return proc.stdout.readline()

    def _kill_proc_locked(self) -> None:
        proc = self._proc
        self._proc = None
        self._held_keys.clear()
        self._held_buttons.clear()
        if proc is None:
            return
        try:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=0.5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    try:
                        proc.wait(timeout=0.5)
                    except subprocess.TimeoutExpired:
                        pass
        except OSError:
            pass
        finally:
            for stream in (proc.stdin, proc.stdout, proc.stderr):
                if stream is not None:
                    try:
                        stream.close()
                    except OSError:
                        pass

    def _start_locked(self) -> None:
        if self._proc is not None and self._proc.poll() is None:
            return
        self._kill_proc_locked()

        if not self.binary_path.exists():
            raise InputError(f"hypr-input binary not found at {self.binary_path}")

        env = self.ipc.session.env()
        try:
            proc = subprocess.Popen(
                [str(self.binary_path), "--daemon"],
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL,
                text=True,
                bufsize=1,
                env=env,
                close_fds=True,
            )
        except OSError as exc:
            raise InputError(f"Failed to start {self.binary_path}: {exc}") from exc

        self._proc = proc
        try:
            line = self._readline_timeout(proc, self.ready_timeout)
        except Exception:
            self._kill_proc_locked()
            raise

        if line.strip() != "READY":
            rc = proc.poll()
            self._kill_proc_locked()
            raise InputError(f"hypr-input failed handshake (got {line!r}, rc={rc})")

        # On a bare headless seat (no physical/VNC devices attached yet), clients
        # asynchronously bind wl_keyboard/wl_pointer after the compositor advertises
        # the new seat capabilities; a brief one-time settle prevents dropping the
        # first keystroke.
        if self.post_ready_settle > 0:
            time.sleep(self.post_ready_settle)

    def close(self) -> None:
        """Gracefully shut down the daemon process if running."""
        with self._lock:
            proc = self._proc
            if proc is None:
                return
            if proc.poll() is None and proc.stdin is not None:
                try:
                    proc.stdin.write("QUIT\n")
                    proc.stdin.flush()
                    proc.wait(timeout=1.0)
                except (OSError, subprocess.TimeoutExpired):
                    pass
            self._kill_proc_locked()

    def _send(self, cmd: str, *, allow_restart: bool = True) -> None:
        if "\n" in cmd or "\r" in cmd:
            raise InputError(f"Daemon command must be single-line, got {cmd!r}")

        with self._lock:
            held = self._has_held_inputs_locked()
            is_idempotent = (cmd == "PING") or (cmd.startswith("MOVE ") and not held)
            can_restart_fresh = allow_restart and not held and (self._op_dispatched == 0 or is_idempotent)
            can_retry_eof = allow_restart and not held and is_idempotent

            # Never silently respawn a dead daemon mid-operation or while modifiers/buttons
            # were held on the previous daemon instance.
            if self._proc is not None and self._proc.poll() is not None:
                if not can_restart_fresh:
                    self._kill_proc_locked()
                    raise InputError(
                        f"hypr-input daemon exited unexpectedly before {cmd!r}; "
                        "refusing to replay with lost input state"
                    )

            self._start_locked()
            proc = self._proc
            assert proc is not None and proc.stdin is not None

            try:
                proc.stdin.write(cmd + "\n")
                proc.stdin.flush()
            except (BrokenPipeError, OSError) as exc:
                self._kill_proc_locked()
                if can_restart_fresh:
                    self._send(cmd, allow_restart=False)
                    return
                raise InputError(f"hypr-input I/O failure during {cmd!r}: {exc}") from exc

            self._sent_since_reset = True
            self._op_dispatched += 1

            try:
                reply = self._readline_timeout(proc, self.reply_timeout)
            except (BrokenPipeError, OSError, InputError) as exc:
                self._kill_proc_locked()
                raise InputError(f"hypr-input I/O failure during {cmd!r}: {exc}") from exc

            if reply == "":
                self._kill_proc_locked()
                if can_retry_eof:
                    self._send(cmd, allow_restart=False)
                    return
                raise InputError(f"hypr-input daemon exited unexpectedly during {cmd!r}")

            reply_stripped = reply.strip()
            if reply_stripped == "OK":
                self._update_held_state_locked(cmd)
                return
            if reply_stripped == "ERR wayland display error":
                self._kill_proc_locked()
                if can_restart_fresh:
                    self._send(cmd, allow_restart=False)
                    return
                raise InputError(f"hypr-input error for {cmd!r}: {reply_stripped}")
            if reply_stripped.startswith("ERR"):
                raise InputError(f"hypr-input error for {cmd!r}: {reply_stripped}")
            raise InputError(f"Unexpected hypr-input reply for {cmd!r}: {reply_stripped!r}")

    def _safe_release_all(self) -> None:
        with self._lock:
            try:
                if (
                    not self._sent_since_reset
                    or self._proc is None
                    or self._proc.poll() is not None
                ):
                    return
                try:
                    self._send("RELEASE_ALL", allow_restart=False)
                except Exception:
                    pass
            finally:
                self._sent_since_reset = False
                self._held_keys.clear()
                self._held_buttons.clear()

    def ping(self) -> None:
        with self._operation():
            self._send("PING")

    def _with_modifiers(self, modifiers: Sequence[str] | None, fn: Any) -> Any:
        mods = [_normalize_key(m) for m in (modifiers or ())]
        if not mods:
            return fn()
        pressed: list[str] = []
        try:
            for mod in mods:
                self._send(f"KEY_DOWN {mod}")
                pressed.append(mod)
            result = fn()
            for mod in reversed(pressed):
                self._send(f"KEY_UP {mod}")
            return result
        except Exception:
            self._safe_release_all()
            raise

    def move(self, x: float, y: float, coord_space: CoordSpace) -> None:
        with self._operation():
            vx, vy, ex, ey = coord_space.canonical_to_virtual_pointer(x, y)
            self._send(f"MOVE {vx} {vy} {ex} {ey}")

    def click(
        self,
        x: float,
        y: float,
        coord_space: CoordSpace,
        *,
        button: str = "left",
        count: int = 1,
        modifiers: Sequence[str] | None = None,
    ) -> None:
        btn = _normalize_button(button)
        cnt = int(count)
        if cnt < 1 or cnt > 3:
            raise ValueError(f"Click count must be 1..3, got {cnt}")
        with self._operation():
            self.move(x, y, coord_space)
            self._with_modifiers(modifiers, lambda: self._send(f"CLICK {btn} {cnt}"))

    def mouse_down(
        self,
        coord_space: CoordSpace,
        *,
        x: float | None = None,
        y: float | None = None,
        button: str = "left",
        modifiers: Sequence[str] | None = None,
    ) -> None:
        btn = _normalize_button(button)
        with self._operation():
            if x is not None and y is not None:
                self.move(x, y, coord_space)
            self._with_modifiers(modifiers, lambda: self._send(f"BTN_DOWN {btn}"))

    def mouse_up(
        self,
        coord_space: CoordSpace,
        *,
        x: float | None = None,
        y: float | None = None,
        button: str = "left",
    ) -> None:
        btn = _normalize_button(button)
        with self._operation():
            if x is not None and y is not None:
                self.move(x, y, coord_space)
            self._send(f"BTN_UP {btn}")

    def drag(
        self,
        path: Sequence[Any],
        coord_space: CoordSpace,
        *,
        button: str = "left",
        modifiers: Sequence[str] | None = None,
        duration_ms: int = 150,
    ) -> None:
        if len(path) < 2:
            raise ValueError(f"drag path requires at least 2 points, got {len(path)}")
        points = [_extract_point(p) for p in path]
        btn = _normalize_button(button)
        dur = max(0, min(MAX_WAIT_MS, int(duration_ms)))

        seg_lengths = [
            math.hypot(points[i + 1][0] - points[i][0], points[i + 1][1] - points[i][1])
            for i in range(len(points) - 1)
        ]
        total_len = sum(seg_lengths)
        num_segs = len(seg_lengths)
        target_total_steps = (
            max(num_segs, min(60, max(5, dur // 15))) if dur > 0 else num_segs
        )

        seg_steps: list[int] = []
        for seg_len in seg_lengths:
            if total_len > 0:
                s = max(1, round(target_total_steps * (seg_len / total_len)))
            else:
                s = max(1, round(target_total_steps / num_segs))
            seg_steps.append(s)

        total_steps = sum(seg_steps)
        step_sleep_ms = int(round(dur / total_steps)) if dur > 0 and total_steps > 0 else 0

        with self._operation():
            self.move(points[0][0], points[0][1], coord_space)

            def _do_drag() -> None:
                self._send(f"BTN_DOWN {btn}")
                try:
                    for idx in range(num_segs):
                        x0, y0 = points[idx]
                        x1, y1 = points[idx + 1]
                        steps = seg_steps[idx]
                        for s in range(1, steps + 1):
                            t = s / float(steps)
                            nx = x0 + (x1 - x0) * t
                            ny = y0 + (y1 - y0) * t
                            self.move(nx, ny, coord_space)
                            if step_sleep_ms > 0:
                                self._send(f"SLEEP {step_sleep_ms}")
                    self._send(f"BTN_UP {btn}")
                except Exception:
                    self._safe_release_all()
                    raise

            self._with_modifiers(modifiers, _do_drag)

    def scroll(
        self,
        coord_space: CoordSpace,
        *,
        x: float | None = None,
        y: float | None = None,
        direction: str | None = None,
        amount: int = 3,
        scroll_x: int | float | None = None,
        scroll_y: int | float | None = None,
        modifiers: Sequence[str] | None = None,
    ) -> None:
        ops: list[tuple[int, int]] = []
        if scroll_x is not None or scroll_y is not None:
            if scroll_y is not None and float(scroll_y) != 0:
                ops.append((0, _delta_to_steps(float(scroll_y))))
            if scroll_x is not None and float(scroll_x) != 0:
                ops.append((1, _delta_to_steps(float(scroll_x))))

        if not ops and direction is not None:
            amt = max(1, min(MAX_SCROLL_STEPS, int(amount)))
            dir_norm = str(direction).strip().lower()
            dir_map = {
                "up": (0, -amt),
                "down": (0, amt),
                "left": (1, -amt),
                "right": (1, amt),
            }
            if dir_norm not in dir_map:
                raise ValueError(
                    f"Unsupported scroll direction {direction!r}; expected up, down, left, or right"
                )
            ops.append(dir_map[dir_norm])

        if not ops:
            if scroll_x is not None or scroll_y is not None:
                if x is not None and y is not None:
                    self.move(x, y, coord_space)
                return
            raise ValueError("scroll requires direction or scroll_x/scroll_y")

        with self._operation():
            if x is not None and y is not None:
                self.move(x, y, coord_space)

            def _do_scroll() -> None:
                for axis, steps in ops:
                    self._send(f"SCROLL {axis} {steps}")

            self._with_modifiers(modifiers, _do_scroll)

    def _detect_paste_keys(self, paste_combo: str | None) -> list[str]:
        if paste_combo:
            return _expand_keys(paste_combo)
        candidates: list[str] = []
        try:
            win = self.ipc.active_window()
            if isinstance(win, dict):
                for key in ("class", "initialClass", "app_id"):
                    val = str(win.get(key) or "").strip().lower()
                    if val:
                        candidates.append(val)
        except Exception:
            pass
        if any(c in _TERMINAL_CLASSES for c in candidates):
            return ["ctrl", "shift", "v"]
        return ["ctrl", "v"]

    def _type_via_keyboard(self, text: str) -> None:
        if not _is_daemon_ascii(text):
            raise ValueError(
                "method='keyboard' only supports ASCII printable text, tab, and newline; "
                "use method='clipboard' or method='auto'"
            )
        raw = text.encode("ascii")
        for start in range(0, len(raw), TYPE_ASCII_CHUNK_BYTES):
            chunk = raw[start : start + TYPE_ASCII_CHUNK_BYTES]
            self._send(f"TYPE_ASCII {chunk.hex()}")

    def _type_via_clipboard(self, text: str, paste_combo: str | None = None) -> None:
        env = self.ipc.session.env()
        paste_keys = self._detect_paste_keys(paste_combo)
        saved: ClipboardSnapshot | None = None
        try:
            saved = clipboard_snapshot(env=env)
        except Exception:
            saved = None
        clipboard_set(text, env=env)
        try:
            self._send(f"SLEEP {CLIPBOARD_PRE_PASTE_MS}")
            self.keypress(paste_keys)
            self._send(f"SLEEP {CLIPBOARD_POST_PASTE_MS}")
        finally:
            if saved is not None:
                try:
                    clipboard_restore(saved, env=env)
                except Exception:
                    pass

    def type_text(
        self,
        text: str,
        *,
        method: str = "auto",
        paste_combo: str | None = None,
    ) -> None:
        if not isinstance(text, str):
            raise ValueError(f"type text must be a string, got {type(text).__name__}")
        if text == "":
            return

        meth = (method or "auto").strip().lower()
        with self._operation():
            if meth == "keyboard":
                self._type_via_keyboard(text)
            elif meth == "clipboard":
                self._type_via_clipboard(text, paste_combo=paste_combo)
            elif meth == "auto":
                if len(text) <= AUTO_KEYBOARD_MAX_LEN and _is_printable_ascii_line(text):
                    self._type_via_keyboard(text)
                else:
                    self._type_via_clipboard(text, paste_combo=paste_combo)
            else:
                raise ValueError(
                    f"Unknown type method {method!r}; expected 'auto', 'keyboard', or 'clipboard'"
                )

    def keypress(self, keys: str | Sequence[str]) -> None:
        expanded = _expand_keys(keys)
        with self._operation():
            self._send("KEY_TAP " + " ".join(expanded))

    def key_down(self, key: str) -> None:
        norm = _normalize_key(key)
        with self._operation():
            self._send(f"KEY_DOWN {norm}")

    def key_up(self, key: str) -> None:
        norm = _normalize_key(key)
        with self._operation():
            self._send(f"KEY_UP {norm}")

    def hold_key(self, key: str, duration_ms: int = 200) -> None:
        norm = _normalize_key(key)
        dur = max(0, min(MAX_WAIT_MS, int(duration_ms)))
        with self._operation():
            self._send(f"KEY_DOWN {norm}")
            try:
                if dur > 0:
                    self._send(f"SLEEP {dur}")
                self._send(f"KEY_UP {norm}")
            except Exception:
                self._safe_release_all()
                raise

    def wait(self, ms: int = 500) -> None:
        dur = max(0, min(MAX_WAIT_MS, int(ms)))
        with self._operation():
            self._send(f"SLEEP {dur}")

    def _dispatch_action(self, action: Mapping[str, Any], coord_space: CoordSpace) -> str:
        act_type = action.get("type") or action.get("action")
        if not isinstance(act_type, str) or not act_type.strip():
            raise ValueError(f"Action missing 'type' field: {action!r}")
        kind = act_type.strip().lower()

        if kind in ("click", "double_click", "triple_click"):
            self.click(
                action["x"],
                action["y"],
                coord_space,
                button=action.get("button", "left"),
                count=_CLICK_COUNTS.get(kind, action.get("count", 1)),
                modifiers=action.get("modifiers"),
            )
        elif kind == "move":
            self.move(action["x"], action["y"], coord_space)
        elif kind == "mouse_down":
            self.mouse_down(
                coord_space,
                x=action.get("x"),
                y=action.get("y"),
                button=action.get("button", "left"),
                modifiers=action.get("modifiers"),
            )
        elif kind == "mouse_up":
            self.mouse_up(
                coord_space,
                x=action.get("x"),
                y=action.get("y"),
                button=action.get("button", "left"),
            )
        elif kind == "drag":
            self.drag(
                action["path"],
                coord_space,
                button=action.get("button", "left"),
                modifiers=action.get("modifiers"),
                duration_ms=action.get("duration_ms", 150),
            )
        elif kind == "scroll":
            self.scroll(
                coord_space,
                x=action.get("x"),
                y=action.get("y"),
                direction=action.get("direction"),
                amount=action.get("amount", 3),
                scroll_x=action.get("scroll_x"),
                scroll_y=action.get("scroll_y"),
                modifiers=action.get("modifiers"),
            )
        elif kind == "type":
            self.type_text(
                action["text"],
                method=action.get("method", "auto"),
                paste_combo=action.get("paste_combo"),
            )
        elif kind == "keypress":
            self.keypress(action["keys"])
        elif kind == "key_down":
            self.key_down(action["key"])
        elif kind == "key_up":
            self.key_up(action["key"])
        elif kind == "hold_key":
            self.hold_key(
                action["key"],
                duration_ms=action.get("duration_ms", 200),
            )
        elif kind == "wait":
            self.wait(action.get("ms", 500))
        else:
            raise ValueError(f"Unknown action type {act_type!r}")
        return kind

    def execute_batch(
        self,
        actions: Sequence[Any],
        coord_space: CoordSpace,
    ) -> dict[str, Any]:
        """Execute a sequence of action dicts with fail-fast + RELEASE_ALL on error.

        Returns an internal `_last_mutating_mono` monotonic timestamp captured right after
        the last completed non-`wait` action (`None` if no mutating action completed);
        callers serializing JSON responses should strip this internal key.
        """
        t0 = time.perf_counter()
        normalized: list[dict[str, Any]] = [
            a.model_dump() if hasattr(a, "model_dump") else dict(a) for a in actions
        ]
        total = len(normalized)
        last_mutating_mono: float | None = None

        with self._operation():
            self._sent_since_reset = False
            for idx, action in enumerate(normalized):
                try:
                    kind = self._dispatch_action(action, coord_space)
                except Exception as exc:
                    self._safe_release_all()
                    return {
                        "ok": False,
                        "executed": idx,
                        "total": total,
                        "failed_index": idx,
                        "failed_action": action,
                        "error": str(exc),
                        "elapsed_ms": round((time.perf_counter() - t0) * 1000.0, 2),
                        "_last_mutating_mono": last_mutating_mono,
                    }
                if kind != "wait":
                    last_mutating_mono = time.monotonic()

        return {
            "ok": True,
            "executed": total,
            "total": total,
            "elapsed_ms": round((time.perf_counter() - t0) * 1000.0, 2),
            "_last_mutating_mono": last_mutating_mono,
        }
