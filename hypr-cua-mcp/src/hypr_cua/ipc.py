"""Hyprland session discovery and direct AF_UNIX socket IPC client."""

from __future__ import annotations

import json
import os
import socket
import subprocess
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Mapping


class HyprlandIPCError(RuntimeError):
    """Raised when Hyprland session discovery or socket IPC fails."""


def _is_utf8_locale(value: str | None) -> bool:
    if not value:
        return False
    low = value.lower()
    return "utf-8" in low or "utf8" in low


def ensure_utf8_locale(env: dict[str, str]) -> dict[str, str]:
    """Ensure LANG/LC_CTYPE/LC_ALL in ``env`` use a UTF-8 locale."""
    if not _is_utf8_locale(env.get("LANG")):
        env["LANG"] = "C.UTF-8"
    if not _is_utf8_locale(env.get("LC_CTYPE")):
        env["LC_CTYPE"] = env["LANG"]
    if env.get("LC_ALL") and not _is_utf8_locale(env.get("LC_ALL")):
        env["LC_ALL"] = "C.UTF-8"
    return env


def _query_hyprctl_instances(xdg_runtime_dir: str) -> list[dict[str, Any]]:
    env = dict(os.environ)
    env["XDG_RUNTIME_DIR"] = xdg_runtime_dir
    try:
        proc = subprocess.run(
            ["hyprctl", "instances", "-j"],
            capture_output=True,
            text=True,
            env=env,
            timeout=3.0,
        )
    except (OSError, subprocess.SubprocessError):
        return []
    if proc.returncode != 0 or not proc.stdout.strip():
        return []
    try:
        data = json.loads(proc.stdout)
    except json.JSONDecodeError:
        return []
    return data if isinstance(data, list) else []


def _query_systemd_user_env() -> dict[str, str]:
    try:
        proc = subprocess.run(
            ["systemctl", "--user", "show-environment"],
            capture_output=True,
            text=True,
            timeout=3.0,
        )
    except (OSError, subprocess.SubprocessError):
        return {}
    if proc.returncode != 0:
        return {}
    out: dict[str, str] = {}
    for line in proc.stdout.splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            out[k] = v
    return out


def _pick_instance(
    instances: list[dict[str, Any]],
    xdg_runtime_dir: str,
    signature: str,
    wayland_display: str,
) -> dict[str, Any] | None:
    if not instances:
        return None

    candidates = [inst for inst in instances if isinstance(inst, dict) and inst.get("instance")]
    if not candidates:
        return None

    if signature:
        matched = [inst for inst in candidates if inst.get("instance") == signature]
        if matched:
            candidates = matched
    elif wayland_display:
        matched = [inst for inst in candidates if inst.get("wl_socket") == wayland_display]
        if matched:
            candidates = matched
        else:
            # Explicit WAYLAND_DISPLAY did not match any returned instance.
            return None

    def _sort_key(inst: dict[str, Any]) -> tuple[int, int, float]:
        sig = str(inst.get("instance", ""))
        sock_exists = int((Path(xdg_runtime_dir) / "hypr" / sig / ".socket.sock").exists())
        pid = inst.get("pid")
        pid_alive = 0
        if isinstance(pid, int) and pid > 0:
            try:
                os.kill(pid, 0)
                pid_alive = 1
            except OSError:
                pid_alive = 0
        ts = inst.get("time", 0)
        try:
            ts_val = float(ts)
        except (TypeError, ValueError):
            ts_val = 0.0
        return (sock_exists, pid_alive, ts_val)

    candidates.sort(key=_sort_key, reverse=True)
    return candidates[0]


@dataclass(frozen=True)
class HyprlandSession:
    """Resolved environment coordinates for a running Hyprland instance."""

    xdg_runtime_dir: str
    signature: str
    wayland_display: str

    @classmethod
    def discover(cls, env: Mapping[str, str] | None = None) -> HyprlandSession:
        """Discover a live Hyprland session.

        Resolution order:
        1. Respect explicit XDG_RUNTIME_DIR (default /run/user/{uid}),
           HYPRLAND_INSTANCE_SIGNATURE, and WAYLAND_DISPLAY from ``env``.
        2. Fill missing signature and/or wayland_display from ``hyprctl instances -j``
           (matching explicit WAYLAND_DISPLAY if set, else newest live instance).
        3. Fallback to ``systemctl --user show-environment``.
        """
        src = os.environ if env is None else env
        explicit_xdg = (src.get("XDG_RUNTIME_DIR") or "").strip()
        xdg_runtime_dir = explicit_xdg or f"/run/user/{os.getuid()}"
        signature = (src.get("HYPRLAND_INSTANCE_SIGNATURE") or "").strip()
        wayland_display = (src.get("WAYLAND_DISPLAY") or "").strip()

        # Step 2: Fill missing vars from `hyprctl instances -j`
        if not signature or not wayland_display:
            instances = _query_hyprctl_instances(xdg_runtime_dir)
            chosen = _pick_instance(instances, xdg_runtime_dir, signature, wayland_display)
            if chosen is not None:
                if not signature:
                    signature = str(chosen.get("instance") or "").strip()
                if not wayland_display:
                    wayland_display = str(chosen.get("wl_socket") or "").strip()

        # Step 3: Fallback to `systemctl --user show-environment`
        if not signature or not wayland_display:
            sd_env = _query_systemd_user_env()
            if not explicit_xdg and sd_env.get("XDG_RUNTIME_DIR"):
                xdg_runtime_dir = sd_env["XDG_RUNTIME_DIR"].strip()
            if not signature and sd_env.get("HYPRLAND_INSTANCE_SIGNATURE"):
                signature = sd_env["HYPRLAND_INSTANCE_SIGNATURE"].strip()
            if not wayland_display and sd_env.get("WAYLAND_DISPLAY"):
                wayland_display = sd_env["WAYLAND_DISPLAY"].strip()

        if not signature:
            raise HyprlandIPCError(
                "Could not discover HYPRLAND_INSTANCE_SIGNATURE from environment, "
                "'hyprctl instances -j', or 'systemctl --user show-environment'."
            )

        return cls(
            xdg_runtime_dir=xdg_runtime_dir,
            signature=signature,
            wayland_display=wayland_display,
        )

    def env(self) -> dict[str, str]:
        """Build a child-process environment with Hyprland vars and UTF-8 locale."""
        out = dict(os.environ)
        out["XDG_RUNTIME_DIR"] = self.xdg_runtime_dir
        if self.signature:
            out["HYPRLAND_INSTANCE_SIGNATURE"] = self.signature
        if self.wayland_display:
            out["WAYLAND_DISPLAY"] = self.wayland_display
        return ensure_utf8_locale(out)

    @property
    def socket_path(self) -> Path:
        return Path(self.xdg_runtime_dir) / "hypr" / self.signature / ".socket.sock"


class HyprlandIPC:
    """Direct AF_UNIX socket client for Hyprland's command socket (.socket.sock)."""

    def __init__(self, session: HyprlandSession | None = None, timeout: float = 5.0) -> None:
        self._session = session
        self.timeout = timeout

    @property
    def session(self) -> HyprlandSession:
        if self._session is None:
            self._session = HyprlandSession.discover()
        return self._session

    def raw(self, cmd: str) -> str:
        """Send a raw command string over .socket.sock and read until EOF."""
        sock_path = self.session.socket_path
        payload = cmd.encode("utf-8")
        try:
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
                sock.settimeout(self.timeout)
                sock.connect(str(sock_path))
                sock.sendall(payload)
                chunks: list[bytes] = []
                while True:
                    chunk = sock.recv(65536)
                    if not chunk:
                        break
                    chunks.append(chunk)
        except OSError as exc:
            raise HyprlandIPCError(
                f"Hyprland IPC error for {cmd!r} on {sock_path}: {exc}"
            ) from exc
        return b"".join(chunks).decode("utf-8", errors="replace")

    def query_json(self, cmd: str) -> Any:
        """Send a JSON query command (e.g. 'j/monitors' or 'monitors') and parse JSON."""
        wire = cmd if (cmd.startswith("j/") or "/" in cmd or cmd.startswith("[")) else f"j/{cmd}"
        text = self.raw(wire)
        if not text.strip():
            raise HyprlandIPCError(f"Empty JSON response for {wire!r}")
        try:
            return json.loads(text)
        except json.JSONDecodeError as exc:
            preview = text[:200]
            raise HyprlandIPCError(
                f"Invalid JSON response for {wire!r}: {exc} (body={preview!r})"
            ) from exc

    def monitors(self) -> list[dict[str, Any]]:
        res = self.query_json("j/monitors")
        if not isinstance(res, list):
            raise HyprlandIPCError(f"Expected list from j/monitors, got {type(res).__name__}")
        return res

    def workspaces(self) -> list[dict[str, Any]]:
        res = self.query_json("j/workspaces")
        if not isinstance(res, list):
            raise HyprlandIPCError(f"Expected list from j/workspaces, got {type(res).__name__}")
        return res

    def active_workspace(self) -> dict[str, Any]:
        res = self.query_json("j/activeworkspace")
        if not isinstance(res, dict):
            raise HyprlandIPCError(
                f"Expected dict from j/activeworkspace, got {type(res).__name__}"
            )
        return res

    def clients(self) -> list[dict[str, Any]]:
        res = self.query_json("j/clients")
        if not isinstance(res, list):
            raise HyprlandIPCError(f"Expected list from j/clients, got {type(res).__name__}")
        return res

    def active_window(self) -> dict[str, Any]:
        res = self.query_json("j/activewindow")
        if not isinstance(res, dict):
            raise HyprlandIPCError(f"Expected dict from j/activewindow, got {type(res).__name__}")
        return res

    def cursor_pos(self) -> dict[str, Any]:
        res = self.query_json("j/cursorpos")
        if not isinstance(res, dict):
            raise HyprlandIPCError(f"Expected dict from j/cursorpos, got {type(res).__name__}")
        return res

    def dispatch(self, dispatcher: str, args: str = "") -> str:
        cmd = f"dispatch {dispatcher} {args}" if args != "" else f"dispatch {dispatcher}"
        return self.raw(cmd)
