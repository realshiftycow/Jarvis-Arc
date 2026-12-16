"""Core Wayland/wlroots computer-use library for Hyprland and Sway MCP servers."""

from .capture import CaptureResult, MAX_PIXELS, capture_screen, capture_zoom
from .clipboard import ClipboardError, clipboard_clear, clipboard_get, clipboard_set
from .coords import CoordSpace, MonitorBox
from .input_client import InputClient, InputError
from .ipc import HyprlandIPC, HyprlandIPCError, HyprlandSession
from .sway_ipc import SwayIPC, SwayIPCError, SwaySession

__all__ = [
    "CaptureResult",
    "ClipboardError",
    "CoordSpace",
    "HyprlandIPC",
    "HyprlandIPCError",
    "HyprlandSession",
    "InputClient",
    "InputError",
    "MAX_PIXELS",
    "MonitorBox",
    "SwayIPC",
    "SwayIPCError",
    "SwaySession",
    "capture_screen",
    "capture_zoom",
    "clipboard_clear",
    "clipboard_get",
    "clipboard_set",
]

__version__ = "0.1.0"
