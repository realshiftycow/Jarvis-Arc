"""Safe Wayland clipboard helpers via wl-copy and wl-paste."""

from __future__ import annotations

import subprocess
from dataclasses import dataclass
from typing import Mapping

_META_MIME_TYPES: frozenset[str] = frozenset(
    {"TARGETS", "SAVE_TARGETS", "TIMESTAMP", "MULTIPLE", "DELETE"}
)


class ClipboardError(RuntimeError):
    """Raised when wl-copy or wl-paste fails."""


@dataclass(frozen=True)
class ClipboardSnapshot:
    """Snapshot of the primary Wayland clipboard offer (empty when mime_type is None)."""

    mime_type: str | None
    data: bytes = b""

    @property
    def is_empty(self) -> bool:
        return self.mime_type is None


def _coerce_env(env: Mapping[str, str] | None) -> dict[str, str] | None:
    return dict(env) if env is not None else None


def _run_wl_paste(
    args: list[str],
    *,
    env: Mapping[str, str] | None = None,
    timeout: float = 5.0,
) -> subprocess.CompletedProcess[bytes]:
    cmd = ["wl-paste", *args]
    try:
        return subprocess.run(
            cmd,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            env=_coerce_env(env),
            timeout=timeout,
            close_fds=True,
        )
    except (OSError, subprocess.SubprocessError) as exc:
        raise ClipboardError(f"wl-paste failed: {exc}") from exc


def _run_wl_copy(
    args: list[str],
    *,
    data: bytes | None = None,
    env: Mapping[str, str] | None = None,
    timeout: float = 5.0,
) -> None:
    """Invoke wl-copy without daemon pipe deadlock or process-group kill.

    wl-copy forks a background daemon that inherits stdout/stderr and the caller's
    process group, so we MUST redirect stdout/stderr to DEVNULL, pass close_fds=True,
    and set start_new_session=True so terminating the MCP server process group does
    not kill the Wayland selection-owner daemon and wipe clipboard contents.
    """
    cmd = ["wl-copy", *args]
    kwargs: dict[str, object] = {
        "stdout": subprocess.DEVNULL,
        "stderr": subprocess.DEVNULL,
        "env": _coerce_env(env),
        "timeout": timeout,
        "close_fds": True,
        "start_new_session": True,
    }
    if data is not None:
        kwargs["input"] = data
    else:
        kwargs["stdin"] = subprocess.DEVNULL

    try:
        proc = subprocess.run(cmd, **kwargs)  # type: ignore[call-overload]
    except (OSError, subprocess.SubprocessError) as exc:
        label = " ".join(cmd)
        raise ClipboardError(f"{label} failed: {exc}") from exc

    if proc.returncode != 0:
        label = " ".join(cmd)
        raise ClipboardError(f"{label} exited with code {proc.returncode}")


def clipboard_get(
    env: Mapping[str, str] | None = None,
    timeout: float = 5.0,
) -> str:
    """Read UTF-8 text from the Wayland clipboard.

    Requests ``text/plain`` explicitly so non-text clipboard entries (e.g.
    ``image/png``) are not decoded into corrupted text. Returns an empty string
    when the clipboard is empty or has no ``text/plain`` offer (wl-paste rc=1).
    """
    proc = _run_wl_paste(["--no-newline", "--type", "text/plain"], env=env, timeout=timeout)
    if proc.returncode == 1:
        return ""
    if proc.returncode != 0:
        err = proc.stderr.decode("utf-8", errors="replace").strip()
        raise ClipboardError(f"wl-paste exited with code {proc.returncode}: {err}")
    return proc.stdout.decode("utf-8", errors="replace")


def clipboard_set(
    text: str,
    env: Mapping[str, str] | None = None,
    timeout: float = 5.0,
) -> None:
    """Write UTF-8 text to the Wayland clipboard without daemon pipe deadlock."""
    _run_wl_copy([], data=text.encode("utf-8"), env=env, timeout=timeout)


def clipboard_clear(
    env: Mapping[str, str] | None = None,
    timeout: float = 5.0,
) -> None:
    """Clear the Wayland clipboard without daemon pipe deadlock."""
    _run_wl_copy(["--clear"], data=None, env=env, timeout=timeout)


def clipboard_snapshot(
    env: Mapping[str, str] | None = None,
    timeout: float = 5.0,
) -> ClipboardSnapshot:
    """Snapshot the primary non-empty Wayland clipboard offer (text or binary).

    Inspects ``wl-paste --list-types``, skips ICCCM/Wayland meta-types
    (``TARGETS``, ``SAVE_TARGETS``, ``TIMESTAMP``, ``MULTIPLE``, ``DELETE``),
    and saves raw bytes for the primary non-empty MIME offer so callers can
    temporarily paste text without destroying binary clipboards (e.g. ``image/png``).
    """
    listed = _run_wl_paste(["--list-types"], env=env, timeout=timeout)
    if listed.returncode == 1:
        return ClipboardSnapshot(mime_type=None)
    if listed.returncode != 0:
        err = listed.stderr.decode("utf-8", errors="replace").strip()
        raise ClipboardError(f"wl-paste --list-types exited with code {listed.returncode}: {err}")

    raw_types = [
        line.strip()
        for line in listed.stdout.decode("utf-8", errors="replace").splitlines()
        if line.strip()
    ]
    seen: set[str] = set()
    slash_types: list[str] = []
    atom_types: list[str] = []
    for mime in raw_types:
        if mime.upper() in _META_MIME_TYPES or mime in seen:
            continue
        seen.add(mime)
        if "/" in mime:
            slash_types.append(mime)
        else:
            atom_types.append(mime)

    for mime in (*slash_types, *atom_types):
        proc = _run_wl_paste(["--no-newline", "--type", mime], env=env, timeout=timeout)
        if proc.returncode == 1:
            continue
        if proc.returncode != 0:
            err = proc.stderr.decode("utf-8", errors="replace").strip()
            raise ClipboardError(
                f"wl-paste --type {mime} exited with code {proc.returncode}: {err}"
            )
        if proc.stdout:
            return ClipboardSnapshot(mime_type=mime, data=proc.stdout)

    return ClipboardSnapshot(mime_type=None)


def clipboard_restore(
    snapshot: ClipboardSnapshot,
    env: Mapping[str, str] | None = None,
    timeout: float = 5.0,
) -> None:
    """Restore a previously captured clipboard snapshot (or clear if empty)."""
    if snapshot.mime_type is None:
        clipboard_clear(env=env, timeout=timeout)
        return
    _run_wl_copy(["--type", snapshot.mime_type], data=snapshot.data, env=env, timeout=timeout)
