"""Shared FastMCP server core for wlroots/Wayland computer-use servers (Hyprland & Sway).

Owns the 12 compositor-agnostic tools (screenshot, zoom, act, click, drag, scroll,
type_text, keypress, wait, get_state, list_windows, clipboard), call/action timing
clock, lazy runtime singletons, and response formatting. Compositor-specific servers
instantiate ``CuaServerApp`` and register only ``focus_window`` and their raw IPC tool
(``hyprctl`` or ``swaymsg``).
"""

from __future__ import annotations

import base64
import functools
import json
import threading
import time
from datetime import datetime
from typing import Annotated, Any, Callable, Optional

import anyio
from mcp.server.fastmcp import FastMCP
from mcp.types import ImageContent, TextContent
from pydantic import Field

from hypr_cua.capture import capture_screen, capture_zoom
from hypr_cua.clipboard import clipboard_clear, clipboard_get, clipboard_set
from hypr_cua.coords import CoordSpace
from hypr_cua.input_client import InputClient
from hypr_cua.schemas import (
    Action,
    Button,
    ClickAction,
    ClipboardAction,
    DEFAULT_MAX_DIM,
    DragAction,
    ImageFormat,
    KeypressAction,
    Point,
    ScrollAction,
    ScrollDirection,
    TypeAction,
    TypeMethod,
    WaitAction,
)

# Keep total planned batch duration safely below a 30s MCP tool timeout.
MAX_BATCH_DURATION_MS = 24_000

# ---------------------------------------------------------------------------
# Shared Annotated parameter aliases (keep rich Codex-safe descriptions DRY)
# ---------------------------------------------------------------------------

MaxDimParam = Annotated[
    int,
    Field(
        ge=0,
        le=8192,
        description=(
            f"Canonical coordinate space max px 0..8192 "
            f"(default {DEFAULT_MAX_DIM}, 0=unscaled logical, capped at 8 MP). "
            "Full-desktop screenshot pixels match action coords 1:1. "
            "If overriding max_dim, pass the same max_dim to act()/zoom()."
        ),
    ),
]
OptionalMaxDimParam = Annotated[
    Optional[int],
    Field(
        ge=0,
        le=8192,
        description=(
            f"Optional canonical coordinate space max px for returned active_window rect "
            f"(0..8192, default {DEFAULT_MAX_DIM} when null, 0=unscaled logical, capped at 8 MP)."
        ),
    ),
]
SettleMsParam = Annotated[
    int,
    Field(
        ge=0,
        le=10000,
        description="Post-action settle delay ms 0..10000 (default 150).",
    ),
]
FormatParam = Annotated[
    ImageFormat,
    Field(
        description="Screenshot encoding: 'webp' (default, compact/fast), 'jpeg' (fastest), or 'png' (lossless).",
    ),
]
QualityParam = Annotated[
    int,
    Field(
        ge=1,
        le=100,
        description="Lossy WebP/JPEG quality 1..100 (default 82; ignored for png).",
    ),
]
IncludeCursorParam = Annotated[
    bool,
    Field(description="Include mouse cursor in capture (default true)."),
]
ActionScreenshotParam = Annotated[
    bool,
    Field(
        description="Capture post-action screenshot (default false). True -> [ImageContent, TextContent(json)]; False -> [TextContent(json)].",
    ),
]
ButtonParam = Annotated[
    Button,
    Field(description="Mouse button: 'left' (default), 'right', or 'middle'."),
]
ModifiersParam = Annotated[
    Optional[list[str]],
    Field(description="Optional modifier keys held atomically, e.g. ['ctrl'], ['shift'] (default null)."),
]
GridParam = Annotated[
    int,
    Field(
        ge=0,
        le=1000,
        description="Optional magenta coordinate grid spacing in canonical pixels (0=off [default], e.g. 100).",
    ),
]
MarkXParam = Annotated[
    Optional[int],
    Field(
        description="Optional canonical X coordinate for green crosshair marker (must pair with mark_y; default null).",
    ),
]
MarkYParam = Annotated[
    Optional[int],
    Field(
        description="Optional canonical Y coordinate for green crosshair marker (must pair with mark_x; default null).",
    ),
]

# ---------------------------------------------------------------------------
# Thread-safe call & action timing clock
# ---------------------------------------------------------------------------


class _CallClock:
    """Thread-safe tracker for wall-clock timestamps and monotonic call/action gaps."""

    def __init__(self) -> None:
        self._lock = threading.Lock()
        self._last_call_mono: float | None = None
        self._last_action_mono: float | None = None

    def reset(self) -> None:
        with self._lock:
            self._last_call_mono = None
            self._last_action_mono = None

    def record_action(self, action_mono: float | None = None) -> None:
        with self._lock:
            mono = time.monotonic() if action_mono is None else float(action_mono)
            if self._last_action_mono is None or mono >= self._last_action_mono:
                self._last_action_mono = mono

    def stamp(self, *, now_mono: float | None = None) -> dict[str, Any]:
        with self._lock:
            now = time.monotonic() if now_mono is None else float(now_mono)
            ts = datetime.now().astimezone().isoformat(timespec="milliseconds")
            prev_call = self._last_call_mono
            last_action = self._last_action_mono
            self._last_call_mono = now
        ms_since_prev_call = (
            max(0, round((now - prev_call) * 1000.0)) if prev_call is not None else None
        )
        ms_since_last_action = (
            max(0, round((now - last_action) * 1000.0)) if last_action is not None else None
        )
        return {
            "timestamp": ts,
            "ms_since_prev_call": ms_since_prev_call,
            "ms_since_last_action": ms_since_last_action,
        }


# ---------------------------------------------------------------------------
# Formatting & validation helpers
# ---------------------------------------------------------------------------


def validate_mark(mark_x: Optional[int], mark_y: Optional[int]) -> Optional[tuple[int, int]]:
    if (mark_x is None) != (mark_y is None):
        raise ValueError("mark_x and mark_y must both be provided together")
    if mark_x is not None and mark_y is not None:
        return (mark_x, mark_y)
    return None


def planned_batch_duration_ms(action_dicts: list[dict[str, Any]], settle_ms: int) -> int:
    total_ms = int(settle_ms)
    for action in action_dicts:
        kind = action.get("type")
        if kind == "wait":
            total_ms += int(action.get("ms", 500))
        elif kind == "hold_key":
            total_ms += int(action.get("duration_ms", 200))
        elif kind == "drag":
            total_ms += int(action.get("duration_ms", 150))
    return total_ms


def validate_batch_duration_budget(action_dicts: list[dict[str, Any]], settle_ms: int) -> None:
    planned_ms = planned_batch_duration_ms(action_dicts, settle_ms)
    if planned_ms > MAX_BATCH_DURATION_MS:
        raise ValueError(
            f"Total planned batch duration ({planned_ms}ms) exceeds {MAX_BATCH_DURATION_MS}ms "
            "budget (below a 30s MCP tool timeout); split into smaller batches or reduce "
            "wait/hold_key/drag/settle_ms."
        )


def format_monitors(raw_monitors: list[dict[str, Any]], cs: Any) -> list[dict[str, Any]]:
    formatted: list[dict[str, Any]] = []
    for raw in raw_monitors:
        if raw.get("disabled", False):
            continue
        mb = cs.monitor_by_name(str(raw.get("name", "")))
        entry: dict[str, Any] = {
            "name": mb.name,
            "focused": bool(mb.focused),
            "scale": mb.scale,
            "transform": mb.transform,
            "physical_size": [mb.phys_w, mb.phys_h],
            "rect": cs.logical_rect_to_canonical(mb.x, mb.y, mb.logical_w, mb.logical_h),
            "logical_rect": {"x": mb.x, "y": mb.y, "width": mb.logical_w, "height": mb.logical_h},
        }
        aw = raw.get("activeWorkspace")
        if isinstance(aw, dict):
            entry["active_workspace"] = {"id": aw.get("id"), "name": aw.get("name")}
        formatted.append(entry)
    return formatted


def format_window(
    win: Optional[dict[str, Any]],
    cs: Any,
    *,
    id_fields: tuple[str, ...] = ("address", "class"),
    focused: Optional[bool] = None,
    compact: bool = False,
) -> Optional[dict[str, Any]]:
    if not win:
        return None
    primary_key = id_fields[0]
    primary_val = win.get(primary_key)
    if primary_val is None or primary_val == "":
        return None

    at = win.get("at") or [0, 0]
    size = win.get("size") or [0, 0]
    lx, ly = float(at[0]), float(at[1])
    lw, lh = float(size[0]), float(size[1])
    ws = win.get("workspace")
    ws_out: Any = (
        {"id": ws.get("id"), "name": ws.get("name")} if isinstance(ws, dict) else ws
    )
    rect = cs.logical_rect_to_canonical(lx, ly, lw, lh)

    base: dict[str, Any] = {
        field: win.get(field) for field in id_fields
    }
    base["title"] = win.get("title", "")
    base["workspace"] = ws_out

    if compact:
        return {**base, "rect": rect}

    if focused is None:
        if "focused" in win:
            focused = bool(win["focused"])
        else:
            focused = win.get("focusHistoryID") == 0
    return {
        **base,
        "pid": win.get("pid"),
        "focused": bool(focused),
        "floating": bool(win.get("floating", False)),
        "fullscreen": bool(win.get("fullscreen", 0)),
        "rect": rect,
        "logical_rect": {"x": lx, "y": ly, "width": lw, "height": lh},
    }


def format_cursor(
    raw_cursor: Optional[dict[str, Any]],
    cs: Any,
    *,
    compact: bool = False,
) -> Optional[dict[str, Any]]:
    if not raw_cursor or "x" not in raw_cursor or "y" not in raw_cursor:
        return None
    lx = float(raw_cursor["x"])
    ly = float(raw_cursor["y"])
    cx, cy = cs.logical_to_canonical(lx, ly)
    out: dict[str, Any] = {
        "x": round(cx),
        "y": round(cy),
    }
    if not compact:
        out["logical_x"] = lx
        out["logical_y"] = ly
    return out


def safe_active_workspace(ipc: Any) -> Optional[dict[str, Any]]:
    try:
        raw = ipc.active_workspace()
    except Exception:
        return None
    if not isinstance(raw, dict) or (raw.get("id") is None and raw.get("name") is None):
        return None
    return {"id": raw.get("id"), "name": raw.get("name")}


def safe_active_window(
    ipc: Any,
    cs: Any,
    *,
    id_fields: tuple[str, ...] = ("address", "class"),
    compact: bool = False,
) -> Optional[dict[str, Any]]:
    try:
        raw = ipc.active_window()
    except Exception:
        return None
    return format_window(raw, cs, id_fields=id_fields, focused=True, compact=compact)


def safe_cursor(
    ipc: Any,
    cs: Any,
    *,
    compact: bool = False,
) -> Optional[dict[str, Any]]:
    try:
        raw = ipc.cursor_pos()
    except Exception:
        return None
    return format_cursor(raw, cs, compact=compact)


# ---------------------------------------------------------------------------
# Shared CUA FastMCP application container
# ---------------------------------------------------------------------------


class CuaServerApp:
    """Shared MCP runtime owning the 12 compositor-agnostic CUA tools."""

    def __init__(
        self,
        *,
        name: str,
        instructions: str,
        compositor_label: str,
        ipc_factory: Callable[[], Any],
        window_id_fields: tuple[str, ...],
        cursor_doc: str = "cursor={x,y}|null",
    ) -> None:
        self.name = name
        self.compositor_label = compositor_label
        self._ipc_factory = ipc_factory
        self._window_id_fields = window_id_fields
        self._primary_id_field = window_id_fields[0]
        self._window_fields_doc = ", ".join(
            (*window_id_fields, "title", "workspace", "pid", "focused", "floating", "fullscreen")
        )
        self._compact_window_doc = (
            "{" + ",".join((*window_id_fields, "title", "workspace", "rect")) + "}|null"
        )
        self._cursor_doc = cursor_doc

        self.mcp = FastMCP(name, instructions=instructions)
        self.clock = _CallClock()
        self._runtime_ipc: Any = None
        self._runtime_input: Any = None

        self._register_shared_tools()

    def configure_runtime(self, *, ipc: Any = None, input_client: Any = None) -> None:
        """Inject explicit IPC/InputClient instances (primarily for tests)."""
        if ipc is not None:
            self._runtime_ipc = ipc
        if input_client is not None:
            self._runtime_input = input_client

    def reset_clock(self) -> None:
        """Reset inter-call and post-action timing state (primarily for tests)."""
        self.clock.reset()

    def reset_runtime(self) -> None:
        """Reset lazily-created runtime singletons and call timing state."""
        if self._runtime_input is not None and hasattr(self._runtime_input, "close"):
            try:
                self._runtime_input.close()
            except Exception:
                pass
        self._runtime_ipc = None
        self._runtime_input = None
        self.reset_clock()

    def get_ipc(self) -> Any:
        if self._runtime_ipc is None:
            self._runtime_ipc = self._ipc_factory()
        return self._runtime_ipc

    def get_input_client(self) -> Any:
        if self._runtime_input is None:
            self._runtime_input = InputClient(self.get_ipc())
        return self._runtime_input

    def record_action(self, action_mono: float | None = None) -> None:
        self.clock.record_action(action_mono)

    def json_block(self, payload: dict[str, Any]) -> TextContent:
        """Attach call timing metadata and serialize an MCP tool JSON response."""
        stamped = {**payload, **self.clock.stamp()}
        return TextContent(type="text", text=json.dumps(stamped, ensure_ascii=False))

    def image_and_json(self, cap: Any, payload: dict[str, Any]) -> list[ImageContent | TextContent]:
        b64 = base64.b64encode(cap.data).decode("ascii")
        return [
            ImageContent(type="image", data=b64, mimeType=cap.mime_type),
            self.json_block(payload),
        ]

    def focus_result(
        self,
        *,
        selector: str,
        ok: bool,
        response: Any,
        resolved_max_dim: int,
    ) -> list[TextContent]:
        """Record a successful focus mutation and return the post-focus JSON payload."""
        if ok:
            self.record_action()
        ipc = self.get_ipc()
        monitors = ipc.monitors()
        cs = CoordSpace.from_monitors(monitors, max_dim=resolved_max_dim)
        active_win = safe_active_window(ipc, cs, id_fields=self._window_id_fields)
        return [
            self.json_block(
                {
                    "ok": ok,
                    "selector": selector,
                    "response": response,
                    "active_window": active_win,
                }
            )
        ]

    # ------------------------------------------------------------------
    # Sync workers offloaded via anyio.to_thread.run_sync
    # ------------------------------------------------------------------

    def _execute_batch_sync(
        self,
        action_dicts: list[dict[str, Any]],
        max_dim: int,
    ) -> tuple[Any, Any, dict[str, Any]]:
        ipc = self.get_ipc()
        monitors = ipc.monitors()
        cs = CoordSpace.from_monitors(monitors, max_dim=max_dim)
        client = self.get_input_client()
        batch_res = dict(client.execute_batch(action_dicts, cs))
        last_mutating_mono = batch_res.pop("_last_mutating_mono", None)
        if last_mutating_mono is not None:
            self.clock.record_action(last_mutating_mono)
        return ipc, cs, batch_res

    def _collect_post_action_sync(
        self,
        ipc: Any,
        cs: Any,
        action_dicts: list[dict[str, Any]],
        batch_res: dict[str, Any],
        *,
        screenshot: bool,
        fmt: ImageFormat,
        quality: int,
        include_cursor: bool,
    ) -> list[ImageContent | TextContent]:
        executed = int(batch_res.get("executed", 0))
        payload: dict[str, Any] = {
            "ok": bool(batch_res.get("ok", False)),
            "executed": executed,
            "total": int(batch_res.get("total", len(action_dicts))),
            "elapsed_ms": batch_res.get("elapsed_ms", 0),
            "active_workspace": safe_active_workspace(ipc),
            "active_window": safe_active_window(
                ipc, cs, id_fields=self._window_id_fields, compact=True
            ),
            "cursor": safe_cursor(ipc, cs, compact=True),
        }
        if not payload["ok"]:
            for key in ("failed_index", "failed_action", "error"):
                if key in batch_res:
                    payload[key] = batch_res[key]

        if screenshot:
            cap = capture_screen(
                ipc,
                cs,
                fmt=fmt,
                quality=quality,
                include_cursor=include_cursor,
            )
            image_meta: dict[str, Any] = {
                "width": cap.width,
                "height": cap.height,
                "format": cap.format,
                "mime_type": cap.mime_type,
                "bytes": len(cap.data),
                "capture_ms": cap.metadata.get("capture_ms"),
            }
            scale_x = cap.metadata.get("scale_x")
            scale_y = cap.metadata.get("scale_y")
            if (scale_x is not None and scale_x != 1.0) or (scale_y is not None and scale_y != 1.0):
                image_meta["scale_x"] = scale_x
                image_meta["scale_y"] = scale_y
            payload["image"] = image_meta
            return self.image_and_json(cap, payload)

        return [self.json_block(payload)]

    async def run_action_dicts(
        self,
        action_dicts: list[dict[str, Any]],
        *,
        screenshot: bool,
        settle_ms: int,
        fmt: ImageFormat,
        quality: int,
        max_dim: int,
        include_cursor: bool,
    ) -> list[ImageContent | TextContent]:
        validate_batch_duration_budget(action_dicts, settle_ms)
        deadline = time.monotonic() + (MAX_BATCH_DURATION_MS / 1000.0)

        ipc, cs, batch_res = await anyio.to_thread.run_sync(
            self._execute_batch_sync, action_dicts, max_dim
        )

        executed = int(batch_res.get("executed", 0))
        if settle_ms > 0 and executed > 0:
            remaining_s = max(0.0, deadline - time.monotonic())
            sleep_s = min(settle_ms / 1000.0, remaining_s)
            if sleep_s > 0:
                await anyio.sleep(sleep_s)

        return await anyio.to_thread.run_sync(
            functools.partial(
                self._collect_post_action_sync,
                ipc,
                cs,
                action_dicts,
                batch_res,
                screenshot=screenshot,
                fmt=fmt,
                quality=quality,
                include_cursor=include_cursor,
            )
        )

    def _screenshot_sync(
        self,
        *,
        monitor: Optional[str],
        fmt: ImageFormat,
        quality: int,
        max_dim: int,
        include_cursor: bool,
        grid: int,
        mark: Optional[tuple[int, int]],
    ) -> list[ImageContent | TextContent]:
        ipc = self.get_ipc()
        monitors = ipc.monitors()
        cs = CoordSpace.from_monitors(monitors, max_dim=max_dim)
        cap = capture_screen(
            ipc,
            cs,
            monitor=monitor,
            fmt=fmt,
            quality=quality,
            include_cursor=include_cursor,
            grid=grid,
            mark=mark,
        )
        meta: dict[str, Any] = {
            **cap.metadata,
            "monitors": format_monitors(monitors, cs),
            "active_workspace": safe_active_workspace(ipc),
            "active_window": safe_active_window(ipc, cs, id_fields=self._window_id_fields),
            "cursor": safe_cursor(ipc, cs),
        }
        return self.image_and_json(cap, meta)

    def _zoom_sync(
        self,
        *,
        x: int,
        y: int,
        width: int,
        height: int,
        fmt: ImageFormat,
        quality: int,
        max_dim: int,
        include_cursor: bool,
        grid: int,
        mark: Optional[tuple[int, int]],
    ) -> list[ImageContent | TextContent]:
        ipc = self.get_ipc()
        monitors = ipc.monitors()
        cs = CoordSpace.from_monitors(monitors, max_dim=max_dim)
        cap = capture_zoom(
            ipc,
            cs,
            x=x,
            y=y,
            width=width,
            height=height,
            fmt=fmt,
            quality=quality,
            include_cursor=include_cursor,
            grid=grid,
            mark=mark,
        )
        meta: dict[str, Any] = {
            **cap.metadata,
            "coord_space": cs.to_dict(),
        }
        return self.image_and_json(cap, meta)

    def _get_state_sync(self, max_dim: int) -> list[TextContent]:
        ipc = self.get_ipc()
        monitors = ipc.monitors()
        cs = CoordSpace.from_monitors(monitors, max_dim=max_dim)

        raw_ws = ipc.active_workspace() or {}
        active_ws = (
            {
                "id": raw_ws.get("id"),
                "name": raw_ws.get("name"),
                "monitor": raw_ws.get("monitor"),
                "windows": raw_ws.get("windows"),
            }
            if raw_ws
            else None
        )

        state = {
            "coord_space": cs.to_dict(),
            "monitors": format_monitors(monitors, cs),
            "active_workspace": active_ws,
            "active_window": format_window(
                ipc.active_window(), cs, id_fields=self._window_id_fields, focused=True
            ),
            "cursor": format_cursor(ipc.cursor_pos(), cs),
        }
        return [self.json_block(state)]

    def _list_windows_sync(self, max_dim: int) -> list[TextContent]:
        ipc = self.get_ipc()
        monitors = ipc.monitors()
        cs = CoordSpace.from_monitors(monitors, max_dim=max_dim)
        clients = ipc.clients()
        active = ipc.active_window() or {}
        active_id = active.get(self._primary_id_field)

        windows: list[dict[str, Any]] = []
        for client in clients:
            if active_id is not None and active_id != "":
                is_focused = client.get(self._primary_id_field) == active_id
            elif "focused" in client:
                is_focused = bool(client["focused"])
            else:
                is_focused = client.get("focusHistoryID") == 0
            formatted = format_window(
                client, cs, id_fields=self._window_id_fields, focused=is_focused
            )
            if formatted is not None:
                windows.append(formatted)
        return [self.json_block({"windows": windows})]

    def _clipboard_sync(self, action: ClipboardAction, text: str) -> list[TextContent]:
        ipc = self.get_ipc()
        env = ipc.session.env()

        if action == "get":
            value = clipboard_get(env=env)
            return [self.json_block({"ok": True, "action": "get", "text": value})]
        if action == "set":
            clipboard_set(text, env=env)
            return [self.json_block({"ok": True, "action": "set", "length": len(text)})]
        if action == "clear":
            clipboard_clear(env=env)
            return [self.json_block({"ok": True, "action": "clear"})]
        raise ValueError(f"Unsupported clipboard action: {action!r}")

    # ------------------------------------------------------------------
    # Shared MCP tool registrations
    # ------------------------------------------------------------------

    def _register_shared_tools(self) -> None:
        mcp = self.mcp

        @mcp.tool(structured_output=False)
        async def screenshot(
            monitor: str = Field(
                default="",
                description="Optional monitor/output name (e.g. 'HDMI-A-1' or 'HEADLESS-1') to capture only that monitor; omit or '' for full desktop.",
            ),
            format: FormatParam = "webp",
            quality: QualityParam = 82,
            max_dim: MaxDimParam = DEFAULT_MAX_DIM,
            include_cursor: IncludeCursorParam = True,
            grid: GridParam = 0,
            mark_x: MarkXParam = None,
            mark_y: MarkYParam = None,
        ) -> list[ImageContent | TextContent]:
            """Capture full desktop or single monitor screenshot.

            Full-desktop pixels match canonical action coordinates 1:1; if overriding max_dim, pass the
            same max_dim to act()/zoom(). Single-monitor captures (`monitor` set) are cropped to that
            monitor and offset by `origin_x`/`origin_y` (add `origin_x`/`origin_y` to pixel coords unless
            the monitor is at (0, 0)).
            Returns [ImageContent, TextContent(json)]: image at content[0] (pass to image()),
            JSON metadata (width, height, format, mime_type, bytes, capture_ms, origin_x, origin_y,
            scale_x, scale_y, coord_space, monitors, active_workspace, active_window, cursor,
            timestamp, ms_since_prev_call, ms_since_last_action) at content[1].text.
            Timing fields: local ISO-8601 `timestamp` (ms), monotonic `ms_since_prev_call`, and
            `ms_since_last_action` (ms since last UI/WM mutation; use to judge UI load delays).
            """
            mark = validate_mark(mark_x, mark_y)
            return await anyio.to_thread.run_sync(
                functools.partial(
                    self._screenshot_sync,
                    monitor=monitor or None,
                    fmt=format,
                    quality=quality,
                    max_dim=max_dim,
                    include_cursor=include_cursor,
                    grid=grid,
                    mark=mark,
                )
            )

        @mcp.tool(structured_output=False)
        async def zoom(
            x: int = Field(
                ...,
                description="Top-left X coordinate of crop region in canonical screenshot coordinates.",
            ),
            y: int = Field(
                ...,
                description="Top-left Y coordinate of crop region in canonical screenshot coordinates.",
            ),
            width: int = Field(
                ...,
                ge=1,
                description="Width of crop region in canonical coordinates (>= 1).",
            ),
            height: int = Field(
                ...,
                ge=1,
                description="Height of crop region in canonical coordinates (>= 1).",
            ),
            format: ImageFormat = Field(
                default="webp",
                description="Image encoding: 'webp' (default, compact high-detail native-res), 'png' (lossless), or 'jpeg'.",
            ),
            quality: int = Field(
                default=90,
                ge=1,
                le=100,
                description="Lossy WebP/JPEG quality 1..100 (default 90; ignored for png).",
            ),
            max_dim: MaxDimParam = DEFAULT_MAX_DIM,
            include_cursor: IncludeCursorParam = True,
            grid: GridParam = 0,
            mark_x: MarkXParam = None,
            mark_y: MarkYParam = None,
        ) -> list[ImageContent | TextContent]:
            """Capture a native-resolution crop of a canonical-coordinate region for fine UI inspection.

            Defaults: format='webp', quality=90 (pass format='png' for lossless crops).
            Fast/tiny (~20ms): chain right after act() in the same script when fine-detail coordinates are
            already known (no extra turn needed).
            Returns [ImageContent, TextContent(json)]: image at content[0], JSON metadata
            (origin_x, origin_y, scale_x, scale_y, image dims, coord_space, timestamp,
            ms_since_prev_call, ms_since_last_action) at content[1].text.
            """
            mark = validate_mark(mark_x, mark_y)
            return await anyio.to_thread.run_sync(
                functools.partial(
                    self._zoom_sync,
                    x=x,
                    y=y,
                    width=width,
                    height=height,
                    fmt=format,
                    quality=quality,
                    max_dim=max_dim,
                    include_cursor=include_cursor,
                    grid=grid,
                    mark=mark,
                )
            )

        act_desc = (
            "Execute 1..50 GUI actions sequentially (fail-fast + RELEASE_ALL) with optional final screenshot.\n\n"
            f"Defaults: screenshot=true, settle_ms=150 (0..10000), format='webp', quality=82, max_dim={DEFAULT_MAX_DIM}, "
            "include_cursor=true. All (x, y) coords are canonical screenshot pixels. Total planned duration "
            "(summed wait/hold_key/drag + settle_ms) must be <= 24000ms (below 30s tool timeout).\n"
            "Action defaults: button='left', click count=1 (1..3), drag duration_ms=150 (0..10000, path len>=2), "
            "scroll amount=3 (1..100; supply direction or scroll_x/scroll_y), type method='auto' (auto|keyboard|clipboard), "
            "hold_key duration_ms=200 (0..10000), wait ms=500 (0..10000).\n"
            "Action fields: scroll_x/scroll_y are pixel deltas (+right/-left, +down/-up px); "
            "type.paste_combo overrides clipboard paste chord (e.g. 'ctrl+shift+v', default auto); "
            "modifiers take a key list (e.g. ['ctrl','shift']); optional (x, y) on mouse_down/mouse_up/scroll must be paired.\n"
            "Key aliases: ctrl, shift, alt, super, "
            "Return, Escape, Tab, BackSpace, space, Delete, Up/Down/Left/Right, Home, End, Page_Up, Page_Down, F1..F12.\n"
            "Timing tip: insert {type: \"wait\", ms: 150} after tab/window-opening shortcuts (ctrl+t, ctrl+l) before "
            "type so the address bar/input focuses first; prefer polling get_state() for active_window.title changes "
            "instead of guessing large settle_ms.\n"
            "Returns [ImageContent, TextContent(json)] when screenshot=true (image at content[0], JSON at content[1].text), "
            "else [TextContent(json)] at content[0].text.\n"
            "JSON keys: {ok, executed, total, elapsed_ms, active_workspace, active_window, cursor, "
            "timestamp, ms_since_prev_call, ms_since_last_action, image?, failed_index?, failed_action?, "
            f"error?}} where active_workspace={{id,name}}|null, active_window={self._compact_window_doc}, "
            f"{self._cursor_doc}. `timestamp` is local ISO-8601 (ms); `ms_since_prev_call` is ms since prior "
            "tool call; `ms_since_last_action` is ms since last non-wait UI/WM action (includes wait/settle/capture)."
        )

        @mcp.tool(structured_output=False, description=act_desc)
        async def act(
            actions: list[Action] = Field(
                ...,
                min_length=1,
                max_length=50,
                description="1..50 sequential actions (canonical screenshot coords; fail-fast with RELEASE_ALL; total wait/hold_key/drag + settle_ms <= 24000ms).",
            ),
            screenshot: bool = Field(
                default=True,
                description="Take post-action screenshot (default true: [image, json]; false: [json]).",
            ),
            settle_ms: SettleMsParam = 150,
            format: FormatParam = "webp",
            quality: QualityParam = 82,
            max_dim: MaxDimParam = DEFAULT_MAX_DIM,
            include_cursor: IncludeCursorParam = True,
        ) -> list[ImageContent | TextContent]:
            action_dicts = [a.model_dump(exclude_none=True) for a in actions]
            return await self.run_action_dicts(
                action_dicts,
                screenshot=screenshot,
                settle_ms=settle_ms,
                fmt=format,
                quality=quality,
                max_dim=max_dim,
                include_cursor=include_cursor,
            )

        @mcp.tool(structured_output=False)
        async def click(
            x: int = Field(..., description="Canonical X coordinate matching screenshot pixels."),
            y: int = Field(..., description="Canonical Y coordinate matching screenshot pixels."),
            button: ButtonParam = "left",
            count: int = Field(
                default=1,
                ge=1,
                le=3,
                description="Click count 1..3 (1=single, 2=double, 3=triple; default 1).",
            ),
            modifiers: ModifiersParam = None,
            screenshot: ActionScreenshotParam = False,
            settle_ms: SettleMsParam = 150,
            format: FormatParam = "webp",
            quality: QualityParam = 82,
            max_dim: MaxDimParam = DEFAULT_MAX_DIM,
        ) -> list[ImageContent | TextContent]:
            """Click at canonical (x, y). For multi-step workflows prefer act()."""
            validated = ClickAction(type="click", x=x, y=y, button=button, count=count, modifiers=modifiers)
            return await self.run_action_dicts(
                [validated.model_dump(exclude_none=True)],
                screenshot=screenshot,
                settle_ms=settle_ms,
                fmt=format,
                quality=quality,
                max_dim=max_dim,
                include_cursor=True,
            )

        @mcp.tool(structured_output=False)
        async def drag(
            path: list[Point] = Field(
                ...,
                min_length=2,
                description="Ordered drag waypoints [{x, y}, ...] in canonical coords (minimum 2 points: start -> ... -> end).",
            ),
            button: ButtonParam = "left",
            modifiers: ModifiersParam = None,
            duration_ms: int = Field(
                default=150,
                ge=0,
                le=10000,
                description="Total drag duration in milliseconds (0..10000, default 150).",
            ),
            screenshot: ActionScreenshotParam = False,
            settle_ms: SettleMsParam = 150,
            format: FormatParam = "webp",
            quality: QualityParam = 82,
            max_dim: MaxDimParam = DEFAULT_MAX_DIM,
        ) -> list[ImageContent | TextContent]:
            """Drag smoothly across canonical waypoints. For multi-step workflows prefer act()."""
            validated = DragAction(
                type="drag",
                path=path,
                button=button,
                modifiers=modifiers,
                duration_ms=duration_ms,
            )
            return await self.run_action_dicts(
                [validated.model_dump(exclude_none=True)],
                screenshot=screenshot,
                settle_ms=settle_ms,
                fmt=format,
                quality=quality,
                max_dim=max_dim,
                include_cursor=True,
            )

        @mcp.tool(structured_output=False)
        async def scroll(
            x: Optional[int] = Field(
                default=None,
                description="Optional canonical X coordinate to move pointer to before scrolling (must pair with y; default null = current cursor).",
            ),
            y: Optional[int] = Field(
                default=None,
                description="Optional canonical Y coordinate to move pointer to before scrolling (must pair with x; default null = current cursor).",
            ),
            direction: Optional[ScrollDirection] = Field(
                default=None,
                description="Scroll direction: 'up', 'down', 'left', or 'right' (used with amount; omit if using scroll_x/scroll_y; default null).",
            ),
            amount: int = Field(
                default=3,
                ge=1,
                le=100,
                description="Wheel clicks when direction is set (1..100, default 3).",
            ),
            scroll_x: Optional[int] = Field(
                default=None,
                description="Horizontal scroll delta in pixels (+right, -left; alternative to direction/amount; default null).",
            ),
            scroll_y: Optional[int] = Field(
                default=None,
                description="Vertical scroll delta in pixels (+down, -up; alternative to direction/amount; default null).",
            ),
            modifiers: ModifiersParam = None,
            screenshot: ActionScreenshotParam = False,
            settle_ms: SettleMsParam = 150,
            format: FormatParam = "webp",
            quality: QualityParam = 82,
            max_dim: MaxDimParam = DEFAULT_MAX_DIM,
        ) -> list[ImageContent | TextContent]:
            """Scroll wheel at optional canonical (x, y). For multi-step workflows prefer act()."""
            validated = ScrollAction(
                type="scroll",
                x=x,
                y=y,
                direction=direction,
                amount=amount,
                scroll_x=scroll_x,
                scroll_y=scroll_y,
                modifiers=modifiers,
            )
            return await self.run_action_dicts(
                [validated.model_dump(exclude_none=True)],
                screenshot=screenshot,
                settle_ms=settle_ms,
                fmt=format,
                quality=quality,
                max_dim=max_dim,
                include_cursor=True,
            )

        @mcp.tool(structured_output=False)
        async def type_text(
            text: str = Field(..., description="Literal UTF-8 text to enter into the focused window."),
            method: TypeMethod = Field(
                default="auto",
                description="Input method: 'auto' (virtual keyboard for short ASCII, clipboard paste for Unicode/multiline/long text), 'keyboard' (ASCII only), or 'clipboard' (wl-copy + paste + restore). Default 'auto'.",
            ),
            paste_combo: str = Field(
                default="",
                description="Optional paste shortcut override when using clipboard method, e.g. 'ctrl+shift+v' (default '' = auto-detected per focused window).",
            ),
            screenshot: ActionScreenshotParam = False,
            settle_ms: SettleMsParam = 150,
            format: FormatParam = "webp",
            quality: QualityParam = 82,
            max_dim: MaxDimParam = DEFAULT_MAX_DIM,
        ) -> list[ImageContent | TextContent]:
            """Type literal text into the focused window. For multi-step workflows prefer act()."""
            validated = TypeAction(
                type="type",
                text=text,
                method=method,
                paste_combo=paste_combo or None,
            )
            return await self.run_action_dicts(
                [validated.model_dump(exclude_none=True)],
                screenshot=screenshot,
                settle_ms=settle_ms,
                fmt=format,
                quality=quality,
                max_dim=max_dim,
                include_cursor=True,
            )

        @mcp.tool(structured_output=False)
        async def keypress(
            keys: list[str] = Field(
                ...,
                min_length=1,
                description="Non-empty list of keys forming a chord, e.g. ['ctrl', 'l'], ['ctrl', 'shift', 't'], or ['Return'].",
            ),
            screenshot: ActionScreenshotParam = False,
            settle_ms: SettleMsParam = 150,
            format: FormatParam = "webp",
            quality: QualityParam = 82,
            max_dim: MaxDimParam = DEFAULT_MAX_DIM,
        ) -> list[ImageContent | TextContent]:
            """Press and release a key or chord. For multi-step workflows prefer act()."""
            validated = KeypressAction(type="keypress", keys=keys)
            return await self.run_action_dicts(
                [validated.model_dump(exclude_none=True)],
                screenshot=screenshot,
                settle_ms=settle_ms,
                fmt=format,
                quality=quality,
                max_dim=max_dim,
                include_cursor=True,
            )

        @mcp.tool(structured_output=False)
        async def wait(
            ms: int = Field(
                default=500,
                ge=0,
                le=10000,
                description="Milliseconds to sleep (0..10000, default 500).",
            ),
            screenshot: ActionScreenshotParam = False,
            format: FormatParam = "webp",
            quality: QualityParam = 82,
            max_dim: MaxDimParam = DEFAULT_MAX_DIM,
        ) -> list[ImageContent | TextContent]:
            """Wait ms milliseconds, optionally returning a fresh screenshot."""
            validated = WaitAction(type="wait", ms=ms)
            return await self.run_action_dicts(
                [validated.model_dump(exclude_none=True)],
                screenshot=screenshot,
                settle_ms=0,
                fmt=format,
                quality=quality,
                max_dim=max_dim,
                include_cursor=True,
            )

        get_state_desc = (
            f"Query {self.compositor_label} desktop state without taking a screenshot (sub-millisecond IPC).\n\n"
            "Returns JSON at content[0].text: {coord_space, monitors, active_workspace, active_window, cursor, "
            "timestamp, ms_since_prev_call, ms_since_last_action} with canonical `rect` and `logical_rect` "
            "(monitors listed once at top level; timing fields track local ISO-8601 time and ms since prior call / UI-WM action)."
        )

        @mcp.tool(structured_output=False, description=get_state_desc)
        async def get_state(max_dim: MaxDimParam = DEFAULT_MAX_DIM) -> list[TextContent]:
            return await anyio.to_thread.run_sync(self._get_state_sync, max_dim)

        list_windows_desc = (
            f"List all {self.compositor_label} windows with canonical and logical geometry (sub-millisecond IPC).\n\n"
            "Returns JSON at content[0].text: {windows, timestamp, ms_since_prev_call, ms_since_last_action}; "
            f"each item in `windows` has {self._window_fields_doc}, "
            "rect (canonical x,y,width,height,center), and logical_rect."
        )

        @mcp.tool(structured_output=False, description=list_windows_desc)
        async def list_windows(max_dim: MaxDimParam = DEFAULT_MAX_DIM) -> list[TextContent]:
            return await anyio.to_thread.run_sync(self._list_windows_sync, max_dim)

        @mcp.tool(structured_output=False)
        async def clipboard(
            action: ClipboardAction = Field(
                default="get",
                description="Clipboard operation: 'get' (read text, default), 'set' (write text), or 'clear' (empty clipboard).",
            ),
            text: str = Field(
                default="",
                description="Literal UTF-8 text to copy to clipboard when action='set' (default ''; ignored for 'get'/'clear').",
            ),
        ) -> list[TextContent]:
            """Read, write, or clear the Wayland clipboard safely via wl-paste / wl-copy.

            Returns JSON at content[0].text: {ok, action, text|length, timestamp, ms_since_prev_call, ms_since_last_action}.
            """
            return await anyio.to_thread.run_sync(self._clipboard_sync, action, text)
