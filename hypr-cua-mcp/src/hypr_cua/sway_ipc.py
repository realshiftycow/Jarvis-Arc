"""Sway session discovery and direct AF_UNIX i3-ipc socket client."""

from __future__ import annotations

import json
import os
import re
import socket
import struct
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Mapping

from .ipc import _query_systemd_user_env, ensure_utf8_locale

_IPC_MAGIC = b"i3-ipc"
_IPC_HEADER = struct.Struct("=6sII")
_MAX_IPC_REPLY_BYTES = 64 * 1024 * 1024

IPC_RUN_COMMAND = 0
IPC_GET_WORKSPACES = 1
IPC_GET_OUTPUTS = 3
IPC_GET_TREE = 4
IPC_GET_MARKS = 5
IPC_GET_BAR_CONFIG = 6
IPC_GET_VERSION = 7
IPC_GET_BINDING_MODES = 8
IPC_GET_CONFIG = 9
IPC_SEND_TICK = 10
IPC_SYNC = 11
IPC_GET_BINDING_STATE = 12
IPC_GET_INPUTS = 100
IPC_GET_SEATS = 101

_IPC_TYPE_BY_NAME: dict[str, int] = {
    "run_command": IPC_RUN_COMMAND,
    "get_workspaces": IPC_GET_WORKSPACES,
    "get_outputs": IPC_GET_OUTPUTS,
    "get_tree": IPC_GET_TREE,
    "get_marks": IPC_GET_MARKS,
    "get_bar_config": IPC_GET_BAR_CONFIG,
    "get_version": IPC_GET_VERSION,
    "get_binding_modes": IPC_GET_BINDING_MODES,
    "get_config": IPC_GET_CONFIG,
    "send_tick": IPC_SEND_TICK,
    "sync": IPC_SYNC,
    "get_binding_state": IPC_GET_BINDING_STATE,
    "get_inputs": IPC_GET_INPUTS,
    "get_seats": IPC_GET_SEATS,
}

_SWAY_TRANSFORMS: dict[str, int] = {
    "normal": 0,
    "90": 1,
    "180": 2,
    "270": 3,
    "flipped": 4,
    "flipped-90": 5,
    "flipped-180": 6,
    "flipped-270": 7,
}

_WAYLAND_DISPLAY_RE = re.compile(r"^wayland-\d+$")
_IGNORED_SWAYMSG_FLAGS = frozenset({"-r", "--raw", "-p", "--pretty", "-q", "--quiet"})


class SwayIPCError(RuntimeError):
    """Raised when Sway session discovery or i3-ipc socket communication fails."""


def _probe_socket_peer_pid(path: Path, timeout: float = 0.5) -> int | None:
    """Connect to an AF_UNIX stream socket; return peer PID (>=0) if alive, else None."""
    if not path.exists():
        return None
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
            sock.settimeout(timeout)
            sock.connect(str(path))
            if hasattr(socket, "SO_PEERCRED"):
                try:
                    raw = sock.getsockopt(
                        socket.SOL_SOCKET, socket.SO_PEERCRED, struct.calcsize("3i")
                    )
                    pid, _, _ = struct.unpack("3i", raw)
                    return pid
                except OSError:
                    return 0
            return 0
    except OSError:
        return None


def _sorted_by_mtime_desc(paths: list[Path]) -> list[Path]:
    entries: list[tuple[float, Path]] = []
    for path in paths:
        try:
            entries.append((path.stat().st_mtime, path))
        except OSError:
            continue
    entries.sort(key=lambda item: item[0], reverse=True)
    return [path for _, path in entries]


def _discover_swaysock(xdg_dir: Path) -> tuple[str, int | None]:
    if not xdg_dir.is_dir():
        return ("", None)
    for path in _sorted_by_mtime_desc(list(xdg_dir.glob("sway-ipc.*.sock"))):
        peer_pid = _probe_socket_peer_pid(path)
        if peer_pid is not None:
            return (str(path), peer_pid if peer_pid > 0 else None)
    return ("", None)


def _discover_wayland_display(xdg_dir: Path, *, expected_pid: int | None = None) -> str:
    if not xdg_dir.is_dir():
        return ""
    candidates = [
        p for p in xdg_dir.glob("wayland-*") if _WAYLAND_DISPLAY_RE.match(p.name)
    ]
    fallback = ""
    for path in _sorted_by_mtime_desc(candidates):
        peer_pid = _probe_socket_peer_pid(path)
        if peer_pid is None:
            continue
        if expected_pid is not None and peer_pid == expected_pid:
            return path.name
        if not fallback:
            fallback = path.name
    return fallback


def _recv_exact(sock: socket.socket, size: int) -> bytes:
    chunks: list[bytes] = []
    remaining = size
    while remaining > 0:
        chunk = sock.recv(min(65536, remaining))
        if not chunk:
            raise SwayIPCError(f"Unexpected EOF from Sway IPC socket ({remaining} bytes remaining)")
        chunks.append(chunk)
        remaining -= len(chunk)
    return b"".join(chunks)


def parse_swaymsg_command(command: str) -> tuple[str, int, str]:
    """Normalize a raw ``swaymsg``-style string into ``(msg_type_name, msg_type_id, payload)``.

    Supports bare query names (``'get_tree'``, ``'get_workspaces'``, ``'get_outputs'``),
    CLI-style flags (``'-t get_tree'``, ``'-r -t get_outputs'``, ``'--type=get_seats'``),
    optional leading ``'swaymsg '`` prefix, and ``run_command`` strings.
    """
    rest = command.strip()
    if rest.lower().startswith("swaymsg ") or rest.lower() == "swaymsg":
        rest = rest[len("swaymsg") :].lstrip()
    if not rest:
        raise ValueError("command must not be empty")

    explicit_type: str | None = None
    while rest:
        tok, *more = rest.split(None, 1)
        tail = more[0].lstrip() if more else ""
        if tok == "--":
            rest = tail
            break
        if tok in _IGNORED_SWAYMSG_FLAGS:
            rest = tail
            continue
        if tok in ("-t", "--type"):
            if not tail:
                raise ValueError(f"{tok} requires a message type argument")
            tparts = tail.split(None, 1)
            explicit_type = tparts[0].strip().lower()
            rest = tparts[1].lstrip() if len(tparts) > 1 else ""
            continue
        if tok.startswith("--type="):
            explicit_type = tok.split("=", 1)[1].strip().lower()
            if not explicit_type:
                raise ValueError("--type= requires a message type")
            rest = tail
            continue
        break

    if explicit_type is None:
        if not rest:
            raise ValueError("command must not be empty")
        first, *others = rest.split(None, 1)
        first_lower = first.lower()
        if first_lower == "subscribe":
            raise ValueError("subscribe is not supported over one-shot swaymsg")
        if first_lower in _IPC_TYPE_BY_NAME:
            explicit_type = first_lower
            rest = others[0].lstrip() if others else ""
        else:
            return ("run_command", IPC_RUN_COMMAND, rest)

    if explicit_type == "subscribe":
        raise ValueError("subscribe is not supported over one-shot swaymsg")
    msg_id = _IPC_TYPE_BY_NAME.get(explicit_type)
    if msg_id is None:
        raise ValueError(
            f"Unsupported sway IPC message type {explicit_type!r}; "
            f"valid types: {', '.join(sorted(_IPC_TYPE_BY_NAME))}"
        )
    if msg_id == IPC_RUN_COMMAND and not rest:
        raise ValueError("run_command requires a non-empty command")
    return (explicit_type, msg_id, rest)


@dataclass(frozen=True)
class SwaySession:
    """Resolved environment coordinates for a running Sway instance."""

    xdg_runtime_dir: str
    swaysock: str
    wayland_display: str
    auto_discovered: bool = False

    @classmethod
    def discover(cls, env: Mapping[str, str] | None = None) -> SwaySession:
        """Discover a live Sway session.

        Resolution order:
        1. Respect explicit ``XDG_RUNTIME_DIR`` (default ``/run/user/{uid}``),
           ``SWAYSOCK`` (or ``I3SOCK``), and ``WAYLAND_DISPLAY`` from ``env``.
        2. Probe live ``sway-ipc.*.sock`` and ``wayland-<N>`` sockets in ``XDG_RUNTIME_DIR``
           (skipping stale dead sockets and preferring the Wayland socket matching Sway's PID).
        3. Fallback to ``systemctl --user show-environment`` for ``XDG_RUNTIME_DIR`` if unset.
        """
        src = os.environ if env is None else env
        explicit_xdg = (src.get("XDG_RUNTIME_DIR") or "").strip()
        xdg_runtime_dir = explicit_xdg or f"/run/user/{os.getuid()}"
        swaysock = (src.get("SWAYSOCK") or src.get("I3SOCK") or "").strip()
        wayland_display = (src.get("WAYLAND_DISPLAY") or "").strip()
        auto_discovered = not bool(swaysock)

        xdg_path = Path(xdg_runtime_dir)
        sway_pid: int | None = None

        if not swaysock:
            swaysock, sway_pid = _discover_swaysock(xdg_path)
            if not swaysock and not explicit_xdg:
                sd_xdg = (_query_systemd_user_env().get("XDG_RUNTIME_DIR") or "").strip()
                if sd_xdg and sd_xdg != xdg_runtime_dir:
                    xdg_runtime_dir = sd_xdg
                    xdg_path = Path(xdg_runtime_dir)
                    swaysock, sway_pid = _discover_swaysock(xdg_path)
        elif not wayland_display:
            peer_pid = _probe_socket_peer_pid(Path(swaysock))
            sway_pid = peer_pid if peer_pid and peer_pid > 0 else None

        if not swaysock:
            raise SwayIPCError(
                "Could not discover a live SWAYSOCK from environment or "
                f"{xdg_runtime_dir}/sway-ipc.*.sock."
            )

        if not wayland_display:
            wayland_display = _discover_wayland_display(xdg_path, expected_pid=sway_pid)
        if not wayland_display:
            raise SwayIPCError(
                "Could not discover a live WAYLAND_DISPLAY socket matching "
                f"{xdg_runtime_dir}/wayland-<N>."
            )

        return cls(
            xdg_runtime_dir=xdg_runtime_dir,
            swaysock=swaysock,
            wayland_display=wayland_display,
            auto_discovered=auto_discovered,
        )

    def env(self) -> dict[str, str]:
        """Build a child-process environment with Sway/Wayland vars and UTF-8 locale."""
        out = dict(os.environ)
        out["XDG_RUNTIME_DIR"] = self.xdg_runtime_dir
        if self.swaysock:
            out["SWAYSOCK"] = self.swaysock
        if self.wayland_display:
            out["WAYLAND_DISPLAY"] = self.wayland_display
        return ensure_utf8_locale(out)

    @property
    def socket_path(self) -> Path:
        return Path(self.swaysock)


def _walk_tree_windows(tree: Mapping[str, Any]) -> list[dict[str, Any]]:
    windows: list[dict[str, Any]] = []

    def walk(node: Mapping[str, Any], ws_id: int | None, ws_name: str | None) -> None:
        ntype = node.get("type")
        if ntype == "workspace":
            num = node.get("num")
            ws_id = int(num) if isinstance(num, int) and num >= 0 else None
            ws_name = str(node.get("name") or "")

        nodes = node.get("nodes") or ()
        floating_nodes = node.get("floating_nodes") or ()
        is_leaf = not nodes and not floating_nodes
        is_window = (
            ntype in ("con", "floating_con")
            and is_leaf
            and (
                node.get("pid") is not None
                or node.get("app_id") is not None
                or node.get("window") is not None
            )
        )
        if is_window and node.get("id") is not None:
            rect = node.get("rect") or {}
            win_props = node.get("window_properties") or {}
            app_id = node.get("app_id") or None
            x11_class = win_props.get("class") or None
            floating_val = str(node.get("floating") or "")
            is_floating = ntype == "floating_con" or floating_val.endswith("_on")
            ws_obj = {"id": ws_id, "name": ws_name} if ws_name is not None else None
            windows.append(
                {
                    "con_id": int(node["id"]),
                    "app_id": app_id,
                    "class": x11_class,
                    "title": str(node.get("name") or ""),
                    "workspace": ws_obj,
                    "pid": node.get("pid"),
                    "focused": bool(node.get("focused", False)),
                    "floating": is_floating,
                    "fullscreen": bool(node.get("fullscreen_mode", 0)),
                    "at": [float(rect.get("x", 0)), float(rect.get("y", 0))],
                    "size": [float(rect.get("width", 0)), float(rect.get("height", 0))],
                }
            )

        for child in nodes:
            if isinstance(child, Mapping):
                walk(child, ws_id, ws_name)
        for child in floating_nodes:
            if isinstance(child, Mapping):
                walk(child, ws_id, ws_name)

    walk(tree, None, None)
    return windows


class SwayIPC:
    """Direct AF_UNIX i3-ipc client for Sway's ``$SWAYSOCK``."""

    def __init__(self, session: SwaySession | None = None, timeout: float = 5.0) -> None:
        self._session = session
        self.timeout = timeout

    @property
    def session(self) -> SwaySession:
        if self._session is None:
            self._session = SwaySession.discover()
        return self._session

    def _exchange(self, sock_path: Path, msg_type: int, payload: str) -> Any:
        raw_payload = payload.encode("utf-8")
        frame = _IPC_HEADER.pack(_IPC_MAGIC, len(raw_payload), msg_type) + raw_payload
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
            sock.settimeout(self.timeout)
            sock.connect(str(sock_path))
            sock.sendall(frame)
            header = _recv_exact(sock, _IPC_HEADER.size)
            magic, reply_len, reply_type = _IPC_HEADER.unpack(header)
            if magic != _IPC_MAGIC:
                raise SwayIPCError(f"Invalid Sway IPC magic {magic!r} from {sock_path}")
            if reply_type != msg_type:
                raise SwayIPCError(
                    f"Sway IPC reply type mismatch: expected {msg_type}, got {reply_type}"
                )
            if reply_len > _MAX_IPC_REPLY_BYTES:
                raise SwayIPCError(f"Sway IPC reply too large: {reply_len} bytes")
            body = _recv_exact(sock, reply_len) if reply_len > 0 else b""
        text = body.decode("utf-8", errors="replace")
        if not text.strip():
            return None
        try:
            return json.loads(text)
        except json.JSONDecodeError as exc:
            raise SwayIPCError(
                f"Invalid JSON from Sway IPC type={msg_type}: {exc} (body={text[:200]!r})"
            ) from exc

    def raw_ipc(self, msg_type: int, payload: str = "") -> Any:
        """Send an i3-ipc message over ``$SWAYSOCK`` and return decoded JSON.

        If the session was auto-discovered and the socket died (e.g. after
        a headless Sway service restarted), re-discovers a live socket once.
        """
        sess = self.session
        try:
            return self._exchange(sess.socket_path, msg_type, payload)
        except OSError as exc:
            if sess.auto_discovered:
                try:
                    fresh = SwaySession.discover()
                except SwayIPCError:
                    fresh = None
                if fresh is not None and fresh.socket_path != sess.socket_path:
                    self._session = fresh
                    try:
                        return self._exchange(fresh.socket_path, msg_type, payload)
                    except OSError as retry_exc:
                        raise SwayIPCError(
                            f"Sway IPC error (type={msg_type}) on {fresh.socket_path}: {retry_exc}"
                        ) from retry_exc
            raise SwayIPCError(
                f"Sway IPC error (type={msg_type}) on {sess.socket_path}: {exc}"
            ) from exc

    def run_command(self, command: str) -> list[dict[str, Any]]:
        res = self.raw_ipc(IPC_RUN_COMMAND, command)
        if not isinstance(res, list):
            raise SwayIPCError(f"Expected list from RUN_COMMAND, got {type(res).__name__}")
        return res

    def outputs_raw(self) -> list[dict[str, Any]]:
        res = self.raw_ipc(IPC_GET_OUTPUTS)
        if not isinstance(res, list):
            raise SwayIPCError(f"Expected list from GET_OUTPUTS, got {type(res).__name__}")
        return res

    def workspaces_raw(self) -> list[dict[str, Any]]:
        res = self.raw_ipc(IPC_GET_WORKSPACES)
        if not isinstance(res, list):
            raise SwayIPCError(f"Expected list from GET_WORKSPACES, got {type(res).__name__}")
        return res

    def tree(self) -> dict[str, Any]:
        res = self.raw_ipc(IPC_GET_TREE)
        if not isinstance(res, dict):
            raise SwayIPCError(f"Expected dict from GET_TREE, got {type(res).__name__}")
        return res

    # ------------------------------------------------------------------
    # Normalized backend methods shared with CuaServerApp / CoordSpace
    # ------------------------------------------------------------------

    def monitors(self) -> list[dict[str, Any]]:
        raw_outputs = self.outputs_raw()
        ws_by_name: dict[str, dict[str, Any]] = {}
        try:
            for ws in self.workspaces_raw():
                wname = str(ws.get("name") or "")
                num = ws.get("num")
                wid = int(num) if isinstance(num, int) and num >= 0 else None
                if wname:
                    ws_by_name[wname] = {"id": wid, "name": wname}
        except SwayIPCError:
            pass

        monitors: list[dict[str, Any]] = []
        for out in raw_outputs:
            rect = out.get("rect") or {}
            mode = out.get("current_mode") or {}
            scale_raw = float(out.get("scale") or 1.0)
            scale = scale_raw if scale_raw > 0 else 1.0
            transform = _SWAY_TRANSFORMS.get(
                str(out.get("transform") or "normal").strip().lower(), 0
            )
            logical_w = float(rect.get("width") or 0)
            logical_h = float(rect.get("height") or 0)
            phys_w = int(mode.get("width") or 0)
            phys_h = int(mode.get("height") or 0)

            if (phys_w <= 0 or phys_h <= 0) and logical_w > 0 and logical_h > 0:
                if transform % 2 == 1:
                    phys_w = max(1, round(logical_h * scale))
                    phys_h = max(1, round(logical_w * scale))
                else:
                    phys_w = max(1, round(logical_w * scale))
                    phys_h = max(1, round(logical_h * scale))

            entry: dict[str, Any] = {
                "name": str(out.get("name") or ""),
                "x": float(rect.get("x", 0)),
                "y": float(rect.get("y", 0)),
                "width": phys_w,
                "height": phys_h,
                "scale": scale,
                "transform": transform,
                "focused": bool(out.get("focused", False)),
                "disabled": not bool(out.get("active", True)),
            }
            if logical_w > 0 and logical_h > 0:
                entry["logical_width"] = logical_w
                entry["logical_height"] = logical_h
            cur_ws = out.get("current_workspace")
            if isinstance(cur_ws, str) and cur_ws:
                entry["activeWorkspace"] = ws_by_name.get(cur_ws, {"id": None, "name": cur_ws})
            monitors.append(entry)
        return monitors

    def clients(self) -> list[dict[str, Any]]:
        return _walk_tree_windows(self.tree())

    def active_window(self) -> dict[str, Any]:
        for win in self.clients():
            if win.get("focused"):
                return win
        return {}

    def workspaces(self) -> list[dict[str, Any]]:
        raw_ws = self.workspaces_raw()
        counts: dict[str, int] = {}
        try:
            for win in self.clients():
                ws = win.get("workspace")
                if isinstance(ws, dict) and ws.get("name"):
                    wname = str(ws["name"])
                    counts[wname] = counts.get(wname, 0) + 1
        except SwayIPCError:
            pass

        result: list[dict[str, Any]] = []
        for ws in raw_ws:
            wname = str(ws.get("name") or "")
            num = ws.get("num")
            wid = int(num) if isinstance(num, int) and num >= 0 else None
            result.append(
                {
                    "id": wid,
                    "name": wname,
                    "monitor": ws.get("output"),
                    "windows": counts.get(wname, 0),
                    "focused": bool(ws.get("focused", False)),
                    "visible": bool(ws.get("visible", False)),
                }
            )
        return result

    def active_workspace(self) -> dict[str, Any]:
        wss = self.workspaces()
        for ws in wss:
            if ws.get("focused"):
                return ws
        for ws in wss:
            if ws.get("visible"):
                return ws
        return wss[0] if wss else {}

    def cursor_pos(self) -> None:
        """Sway IPC does not expose pointer coordinates."""
        return None
