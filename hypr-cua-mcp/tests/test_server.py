"""Tests for hypr_cua.schemas and hypr_cua.server MCP surface."""

from __future__ import annotations

import asyncio
import base64
import json
import os
import re
import stat
import subprocess
import sys
import textwrap
import time
from dataclasses import dataclass
from datetime import datetime
from pathlib import Path
from typing import Any
from unittest.mock import MagicMock

import pytest
from mcp.types import ImageContent, TextContent
from pydantic import TypeAdapter, ValidationError

from hypr_cua import schemas, server, server_core
from hypr_cua.input_client import InputClient

ROOT = Path(__file__).resolve().parent.parent
RUN_MCP = ROOT / "run-mcp.sh"

CORE_TOOLS = {
    "screenshot",
    "zoom",
    "act",
    "get_state",
    "list_windows",
    "focus_window",
    "hyprctl",
    "clipboard",
}

EXPECTED_TOOLS = CORE_TOOLS | {
    "click",
    "drag",
    "scroll",
    "type_text",
    "keypress",
    "wait",
}

EXPECTED_ACTION_TYPES = (
    "click",
    "double_click",
    "triple_click",
    "move",
    "mouse_down",
    "mouse_up",
    "drag",
    "scroll",
    "type",
    "keypress",
    "key_down",
    "key_up",
    "hold_key",
    "wait",
)


# ---------------------------------------------------------------------------
# Helpers & Fakes
# ---------------------------------------------------------------------------


@dataclass
class FakeMonitorBox:
    name: str
    x: float
    y: float
    phys_w: int
    phys_h: int
    logical_w: float
    logical_h: float
    scale: float
    transform: int
    focused: bool


class FakeCoordSpace:
    """Minimal CoordSpace stand-in for pure server unit tests."""

    def __init__(self, monitors: list[dict[str, Any]], max_dim: int = 1920) -> None:
        self.max_dim = max_dim
        self._monitors: dict[str, FakeMonitorBox] = {}
        active = [m for m in monitors if not m.get("disabled", False)]
        min_x = min(float(m["x"]) for m in active)
        min_y = min(float(m["y"]) for m in active)
        max_x = max(float(m["x"]) + m["width"] / m["scale"] for m in active)
        max_y = max(float(m["y"]) + m["height"] / m["scale"] for m in active)
        for m in active:
            lw = m["width"] / m["scale"]
            lh = m["height"] / m["scale"]
            if m.get("transform", 0) % 2 == 1:
                lw, lh = lh, lw
            self._monitors[m["name"]] = FakeMonitorBox(
                name=m["name"],
                x=float(m["x"]),
                y=float(m["y"]),
                phys_w=int(m["width"]),
                phys_h=int(m["height"]),
                logical_w=lw,
                logical_h=lh,
                scale=float(m["scale"]),
                transform=int(m.get("transform", 0)),
                focused=bool(m.get("focused", False)),
            )
        self.min_x = min_x
        self.min_y = min_y
        self.logical_w = max_x - min_x
        self.logical_h = max_y - min_y
        self.scale = min(1.0, max_dim / max(self.logical_w, self.logical_h)) if max_dim > 0 else 1.0
        self.width = max(1, round(self.logical_w * self.scale))
        self.height = max(1, round(self.logical_h * self.scale))

    @classmethod
    def from_monitors(cls, monitors: list[dict[str, Any]], max_dim: int = 1920) -> FakeCoordSpace:
        return cls(monitors, max_dim=max_dim)

    def logical_to_canonical(self, lx: float, ly: float) -> tuple[float, float]:
        return ((lx - self.min_x) * self.scale, (ly - self.min_y) * self.scale)

    def logical_rect_to_canonical(self, x: float, y: float, w: float, h: float) -> dict[str, Any]:
        cx = round((x - self.min_x) * self.scale)
        cy = round((y - self.min_y) * self.scale)
        cw = round(w * self.scale)
        ch = round(h * self.scale)
        return {
            "x": cx,
            "y": cy,
            "width": cw,
            "height": ch,
            "center": [cx + cw // 2, cy + ch // 2],
        }

    def monitor_by_name(self, name: str) -> FakeMonitorBox:
        return self._monitors[name]

    def to_dict(self) -> dict[str, Any]:
        return {
            "width": self.width,
            "height": self.height,
            "scale": self.scale,
            "max_dim": self.max_dim,
            "logical_origin": [self.min_x, self.min_y],
            "logical_size": [self.logical_w, self.logical_h],
        }


@dataclass
class FakeCaptureResult:
    data: bytes
    mime_type: str
    format: str
    width: int
    height: int
    metadata: dict[str, Any]


SAMPLE_MONITORS = [
    {
        "id": 0,
        "name": "HDMI-A-1",
        "x": 0,
        "y": 0,
        "width": 3840,
        "height": 2160,
        "scale": 1.0,
        "transform": 0,
        "focused": True,
        "activeWorkspace": {"id": 2, "name": "2"},
    }
]

SAMPLE_ACTIVE_WINDOW = {
    "address": "0x55aa01",
    "class": "kitty",
    "title": "zsh — hypr-cua-mcp",
    "workspace": {"id": 2, "name": "2"},
    "pid": 4242,
    "at": [200, 100],
    "size": [1600, 1000],
    "floating": False,
    "fullscreen": 0,
    "focusHistoryID": 0,
}

SAMPLE_CLIENTS = [
    SAMPLE_ACTIVE_WINDOW,
    {
        "address": "0x55aa02",
        "class": "zen",
        "title": "Docs",
        "workspace": {"id": 1, "name": "1"},
        "pid": 9001,
        "at": [0, 0],
        "size": [3840, 2160],
        "floating": False,
        "fullscreen": 1,
        "focusHistoryID": 1,
    },
]


def _make_fake_ipc() -> MagicMock:
    ipc = MagicMock()
    ipc.session = MagicMock()
    ipc.session.env.return_value = {"WAYLAND_DISPLAY": "wayland-1", "XDG_RUNTIME_DIR": "/run/user/1000"}
    ipc.monitors.return_value = SAMPLE_MONITORS
    ipc.active_workspace.return_value = {"id": 2, "name": "2", "monitor": "HDMI-A-1", "windows": 1}
    ipc.active_window.return_value = SAMPLE_ACTIVE_WINDOW
    ipc.clients.return_value = SAMPLE_CLIENTS
    ipc.cursor_pos.return_value = {"x": 1920, "y": 1080}
    ipc.dispatch.return_value = "ok"
    ipc.raw.return_value = "ok"
    return ipc


@pytest.fixture()
def mocked_server(monkeypatch: pytest.MonkeyPatch):
    """Patch server runtime with deterministic mocks (no live Hyprland touched)."""
    ipc = _make_fake_ipc()
    input_client = MagicMock()
    input_client.execute_batch.side_effect = lambda actions, cs: {
        "ok": True,
        "executed": len(actions),
        "total": len(actions),
        "elapsed_ms": 12.5,
        "_last_mutating_mono": (
            time.monotonic()
            if any(str(a.get("type") or "").lower() != "wait" for a in actions)
            else None
        ),
    }

    def fake_capture_screen(_ipc, cs, *, monitor=None, fmt="webp", quality=82, include_cursor=True, grid=0, mark=None):
        mime = {"webp": "image/webp", "jpeg": "image/jpeg", "png": "image/png"}[fmt]
        return FakeCaptureResult(
            data=b"FAKE_SCREEN_BYTES",
            mime_type=mime,
            format=fmt,
            width=cs.width,
            height=cs.height,
            metadata={
                "width": cs.width,
                "height": cs.height,
                "format": fmt,
                "mime_type": mime,
                "bytes": len(b"FAKE_SCREEN_BYTES"),
                "capture_ms": 42.0,
                "monitor": monitor,
                "origin_x": 0,
                "origin_y": 0,
                "scale_x": 1.0,
                "scale_y": 1.0,
                "coord_space": cs.to_dict(),
            },
        )

    def fake_capture_zoom(_ipc, cs, *, x, y, width, height, fmt="webp", quality=90, include_cursor=True, grid=0, mark=None):
        mime = {"webp": "image/webp", "jpeg": "image/jpeg", "png": "image/png"}[fmt]
        return FakeCaptureResult(
            data=b"FAKE_ZOOM_BYTES",
            mime_type=mime,
            format=fmt,
            width=width * 2,
            height=height * 2,
            metadata={
                "origin_x": x,
                "origin_y": y,
                "region_width": width,
                "region_height": height,
                "scale_x": 2.0,
                "scale_y": 2.0,
                "width": width * 2,
                "height": height * 2,
                "format": fmt,
                "mime_type": mime,
                "bytes": len(b"FAKE_ZOOM_BYTES"),
                "capture_ms": 15.0,
            },
        )

    clip_state = {"value": "initial clip"}

    server.reset_runtime()
    server.configure_runtime(ipc=ipc, input_client=input_client)
    monkeypatch.setattr(server_core, "CoordSpace", FakeCoordSpace)
    monkeypatch.setattr(server_core, "capture_screen", fake_capture_screen)
    monkeypatch.setattr(server_core, "capture_zoom", fake_capture_zoom)
    monkeypatch.setattr(server_core, "clipboard_get", lambda env=None: clip_state["value"])
    monkeypatch.setattr(server_core, "clipboard_set", lambda text, env=None: clip_state.__setitem__("value", text))
    monkeypatch.setattr(server_core, "clipboard_clear", lambda env=None: clip_state.__setitem__("value", ""))

    yield ipc, input_client, clip_state
    server.reset_runtime()


# ---------------------------------------------------------------------------
# 1. MCP Registration, Instructions, & Schema Hygiene
# ---------------------------------------------------------------------------


def _walk_schema(node: Any, path: str = "$"):
    if isinstance(node, dict):
        yield path, node
        for k, v in node.items():
            yield from _walk_schema(v, f"{path}.{k}")
    elif isinstance(node, list):
        for i, item in enumerate(node):
            yield from _walk_schema(item, f"{path}[{i}]")


def test_instructions_concise_and_informative():
    inst = server.mcp.instructions
    assert inst is not None
    assert len(inst) <= 245, f"instructions too long ({len(inst)} chars): {inst!r}"
    assert "canonical" in inst.lower()
    for tool_name in CORE_TOOLS:
        assert tool_name in inst, f"SERVER_INSTRUCTIONS missing core tool {tool_name!r}: {inst!r}"
    assert "hyprctl/focus_window" in inst
    assert "not hotkeys/bash" in inst
    assert "batch in act()" in inst.lower()
    assert "chain" in inst.lower() and "1 script" in inst.lower()
    assert "image(content[0])" in inst
    assert "content[1].text" in inst


def test_all_expected_tools_registered_without_output_schema():
    tools = asyncio.run(server.mcp.list_tools())
    names = {t.name for t in tools}
    assert names == EXPECTED_TOOLS
    for t in tools:
        assert t.outputSchema is None, f"Tool {t.name} must set structured_output=False"
        assert t.description and len(t.description.strip()) > 10


def test_json_schema_hygiene_no_oneof_and_rich_descriptions():
    tools = asyncio.run(server.mcp.list_tools())
    tools_by_name = {t.name: t for t in tools}

    for tool in tools:
        schema = tool.inputSchema
        for path, obj in _walk_schema(schema):
            assert "oneOf" not in obj, f"Forbidden oneOf in {tool.name} at {path}"
            assert "discriminator" not in obj, f"Avoid discriminator in {tool.name} at {path}"

        # Every top-level parameter must have a meaningful description.
        for prop_name, prop_schema in schema.get("properties", {}).items():
            desc = prop_schema.get("description", "")
            assert desc and len(desc) >= 15, f"{tool.name}.{prop_name} missing rich description: {desc!r}"

        # Every nested $defs model property must also have a description.
        for def_name, def_schema in schema.get("$defs", {}).items():
            for prop_name, prop_schema in def_schema.get("properties", {}).items():
                desc = prop_schema.get("description", "")
                assert desc and len(desc) >= 15, (
                    f"{tool.name}.$defs.{def_name}.{prop_name} missing rich description: {desc!r}"
                )

    # Verify `act.actions` uses `anyOf` covering all 14 action variants with required `type`.
    act_schema = tools_by_name["act"].inputSchema
    items_schema = act_schema["properties"]["actions"]["items"]
    assert "anyOf" in items_schema
    assert len(items_schema["anyOf"]) == len(EXPECTED_ACTION_TYPES)

    seen_types: set[str] = set()
    defs = act_schema["$defs"]
    for ref_entry in items_schema["anyOf"]:
        ref_name = ref_entry["$ref"].split("/")[-1]
        model_schema = defs[ref_name]
        assert "type" in model_schema.get("required", []), f"{ref_name} must require 'type'"
        const_val = model_schema["properties"]["type"].get("const")
        assert isinstance(const_val, str)
        seen_types.add(const_val)
    assert seen_types == set(EXPECTED_ACTION_TYPES)


# ---------------------------------------------------------------------------
# 2. Action Union Schema Validation
# ---------------------------------------------------------------------------


def test_action_union_parses_all_14_primitives():
    adapter = TypeAdapter(schemas.Action)
    samples = [
        {"type": "click", "x": 100, "y": 200, "button": "right", "count": 2, "modifiers": ["ctrl"]},
        {"type": "double_click", "x": 10, "y": 20},
        {"type": "triple_click", "x": 10, "y": 20, "button": "left"},
        {"type": "move", "x": 50, "y": 60},
        {"type": "mouse_down", "x": 10, "y": 20, "button": "left", "modifiers": ["shift"]},
        {"type": "mouse_up"},
        {"type": "drag", "path": [{"x": 10, "y": 10}, {"x": 200, "y": 250}], "duration_ms": 300},
        {"type": "scroll", "x": 500, "y": 400, "direction": "down", "amount": 5},
        {"type": "scroll", "scroll_x": 0, "scroll_y": -120, "modifiers": ["ctrl"]},
        {"type": "type", "text": "hello zażółć", "method": "auto"},
        {"type": "keypress", "keys": ["ctrl", "l"]},
        {"type": "key_down", "key": "shift"},
        {"type": "key_up", "key": "shift"},
        {"type": "hold_key", "key": "space", "duration_ms": 250},
        {"type": "wait", "ms": 300},
    ]
    parsed_types = set()
    for sample in samples:
        obj = adapter.validate_python(sample)
        parsed_types.add(obj.type)
    assert parsed_types == set(EXPECTED_ACTION_TYPES)


@pytest.mark.parametrize(
    "bad_action",
    [
        {"type": "click", "x": 10, "y": 10, "count": 4},
        {"type": "click", "x": 10, "y": 10, "button": "back"},
        {"type": "drag", "path": [{"x": 1, "y": 2}]},
        {"type": "scroll"},  # neither direction nor scroll_x/scroll_y
        {"type": "scroll", "x": 10, "direction": "down"},  # unpaired x/y
        {"type": "mouse_down", "x": 10},  # unpaired x/y
        {"type": "keypress", "keys": []},
        {"type": "wait", "ms": 20000},
        {"type": "unknown", "x": 1},
    ],
)
def test_action_union_rejects_invalid_inputs(bad_action: dict[str, Any]):
    adapter = TypeAdapter(schemas.Action)
    with pytest.raises(ValidationError):
        adapter.validate_python(bad_action)


# ---------------------------------------------------------------------------
# 3. Content Ordering ([ImageContent, TextContent]) & Tool Execution
# ---------------------------------------------------------------------------


def test_screenshot_content_ordering_and_metadata(mocked_server):
    result = asyncio.run(server.mcp.call_tool("screenshot", {"format": "webp", "max_dim": 1920}))
    assert isinstance(result, list)
    assert len(result) == 2
    assert isinstance(result[0], ImageContent)
    assert result[0].type == "image"
    assert result[0].mimeType == "image/webp"
    assert base64.b64decode(result[0].data) == b"FAKE_SCREEN_BYTES"

    assert isinstance(result[1], TextContent)
    meta = json.loads(result[1].text)
    assert meta["width"] == 1920
    assert meta["height"] == 1080
    assert meta["coord_space"]["scale"] == pytest.approx(0.5)
    assert "monitors" not in meta["coord_space"]
    assert len(meta["monitors"]) == 1
    assert meta["monitors"][0]["rect"] == {"x": 0, "y": 0, "width": 1920, "height": 1080, "center": [960, 540]}
    assert meta["active_workspace"] == {"id": 2, "name": "2"}
    assert meta["active_window"]["class"] == "kitty"
    assert meta["active_window"]["rect"] == {"x": 100, "y": 50, "width": 800, "height": 500, "center": [500, 300]}
    assert meta["cursor"] == {"x": 960, "y": 540, "logical_x": 1920.0, "logical_y": 1080.0}


def test_screenshot_active_workspace_empty_and_ipc_error(mocked_server):
    ipc, _, _ = mocked_server

    # Empty workspace: active_window is None, active_workspace still populated
    ipc.active_workspace.return_value = {"id": 3, "name": "3", "monitor": "HDMI-A-1", "windows": 0}
    ipc.active_window.return_value = {}
    res_empty = asyncio.run(server.mcp.call_tool("screenshot", {}))
    meta_empty = json.loads(res_empty[1].text)
    assert meta_empty["active_workspace"] == {"id": 3, "name": "3"}
    assert meta_empty["active_window"] is None

    # IPC error on active_workspace degrades gracefully to None
    ipc.active_workspace.side_effect = RuntimeError("ipc unavailable")
    res_err = asyncio.run(server.mcp.call_tool("screenshot", {}))
    meta_err = json.loads(res_err[1].text)
    assert meta_err["active_workspace"] is None


def test_screenshot_rejects_unpaired_mark(mocked_server):
    with pytest.raises(Exception, match="mark_x and mark_y"):
        asyncio.run(server.mcp.call_tool("screenshot", {"mark_x": 100}))


def test_zoom_content_ordering_and_metadata(mocked_server, monkeypatch: pytest.MonkeyPatch):
    orig_capture_zoom = server_core.capture_zoom
    seen_zoom_kwargs: list[dict[str, Any]] = []

    def _spy_capture_zoom(*args: Any, **kwargs: Any) -> Any:
        seen_zoom_kwargs.append(dict(kwargs))
        return orig_capture_zoom(*args, **kwargs)

    monkeypatch.setattr(server_core, "capture_zoom", _spy_capture_zoom)

    # Default zoom uses high-quality WebP (quality=90)
    result = asyncio.run(
        server.mcp.call_tool("zoom", {"x": 100, "y": 200, "width": 300, "height": 150})
    )
    assert len(result) == 2
    assert isinstance(result[0], ImageContent)
    assert result[0].mimeType == "image/webp"
    assert base64.b64decode(result[0].data) == b"FAKE_ZOOM_BYTES"

    assert isinstance(result[1], TextContent)
    meta = json.loads(result[1].text)
    assert meta["format"] == "webp"
    assert meta["mime_type"] == "image/webp"
    assert meta["origin_x"] == 100
    assert meta["origin_y"] == 200
    assert meta["scale_x"] == 2.0
    assert meta["scale_y"] == 2.0
    assert meta["width"] == 600
    assert meta["height"] == 300
    assert "monitors" not in meta["coord_space"]
    assert seen_zoom_kwargs[0]["fmt"] == "webp"
    assert seen_zoom_kwargs[0]["quality"] == 90

    # Explicit format="png" opt-in still returns lossless PNG
    res_png = asyncio.run(
        server.mcp.call_tool("zoom", {"x": 100, "y": 200, "width": 300, "height": 150, "format": "png"})
    )
    assert len(res_png) == 2
    assert isinstance(res_png[0], ImageContent)
    assert res_png[0].mimeType == "image/png"
    meta_png = json.loads(res_png[1].text)
    assert meta_png["format"] == "png"
    assert meta_png["mime_type"] == "image/png"
    assert seen_zoom_kwargs[1]["fmt"] == "png"


TIMING_KEYS = {"timestamp", "ms_since_prev_call", "ms_since_last_action"}
ISO_MS_RE = re.compile(r"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.\d{3}(?:Z|[+-]\d{2}:\d{2})$")


def _assert_valid_timing(payload: dict[str, Any]) -> None:
    assert "_last_mutating_mono" not in payload
    for key in TIMING_KEYS:
        assert key in payload, f"Missing timing key {key!r} in {payload!r}"
    ts = payload["timestamp"]
    assert isinstance(ts, str) and ISO_MS_RE.match(ts), f"Bad ISO-ms timestamp: {ts!r}"
    parsed = datetime.fromisoformat(ts)
    assert parsed.tzinfo is not None
    for delta_key in ("ms_since_prev_call", "ms_since_last_action"):
        val = payload[delta_key]
        assert val is None or (isinstance(val, int) and not isinstance(val, bool) and val >= 0), (
            f"Bad {delta_key}: {val!r}"
        )


def _strip_timing(payload: dict[str, Any]) -> dict[str, Any]:
    _assert_valid_timing(payload)
    return {k: v for k, v in payload.items() if k not in TIMING_KEYS}


def test_act_with_and_without_screenshot(mocked_server):
    _, input_client, _ = mocked_server
    actions = [
        {"type": "click", "x": 500, "y": 300},
        {"type": "type", "text": "echo hi"},
        {"type": "keypress", "keys": ["Return"]},
    ]
    res_img = asyncio.run(
        server.mcp.call_tool("act", {"actions": actions, "screenshot": True, "settle_ms": 0})
    )
    assert len(res_img) == 2
    assert isinstance(res_img[0], ImageContent)
    assert res_img[0].mimeType == "image/webp"
    assert isinstance(res_img[1], TextContent)
    payload = json.loads(res_img[1].text)
    _assert_valid_timing(payload)
    assert set(payload.keys()) == {
        "ok",
        "executed",
        "total",
        "elapsed_ms",
        "active_workspace",
        "active_window",
        "cursor",
        "image",
        *TIMING_KEYS,
    }
    assert "coord_space" not in payload
    assert "monitors" not in payload
    assert payload["ok"] is True
    assert payload["executed"] == 3
    assert payload["total"] == 3
    assert payload["active_workspace"] == {"id": 2, "name": "2"}
    assert set(payload["active_window"].keys()) == {"address", "class", "title", "workspace", "rect"}
    assert "logical_rect" not in payload["active_window"]
    assert payload["active_window"]["class"] == "kitty"
    assert payload["active_window"]["rect"] == {
        "x": 100,
        "y": 50,
        "width": 800,
        "height": 500,
        "center": [500, 300],
    }
    assert payload["cursor"] == {"x": 960, "y": 540}
    assert "logical_x" not in payload["cursor"]
    assert "logical_y" not in payload["cursor"]
    assert payload["image"]["width"] == 1920
    # 1:1 capture omits scale_x/scale_y
    assert "scale_x" not in payload["image"]
    assert "scale_y" not in payload["image"]

    sent_actions = input_client.execute_batch.call_args.args[0]
    assert [a["type"] for a in sent_actions] == ["click", "type", "keypress"]

    res_no_img = asyncio.run(
        server.mcp.call_tool("act", {"actions": actions, "screenshot": False, "settle_ms": 0})
    )
    assert len(res_no_img) == 1
    assert isinstance(res_no_img[0], TextContent)
    no_img_payload = json.loads(res_no_img[0].text)
    _assert_valid_timing(no_img_payload)
    assert set(no_img_payload.keys()) == {
        "ok",
        "executed",
        "total",
        "elapsed_ms",
        "active_workspace",
        "active_window",
        "cursor",
        *TIMING_KEYS,
    }
    assert no_img_payload["ok"] is True
    assert no_img_payload["active_workspace"] == {"id": 2, "name": "2"}


def test_act_includes_image_scale_when_non_unit(mocked_server, monkeypatch: pytest.MonkeyPatch):
    def fake_scaled_capture(_ipc, cs, **kwargs):
        return FakeCaptureResult(
            data=b"SCALED",
            mime_type="image/webp",
            format="webp",
            width=1600,
            height=900,
            metadata={
                "width": 1600,
                "height": 900,
                "format": "webp",
                "mime_type": "image/webp",
                "bytes": 6,
                "capture_ms": 11.0,
                "scale_x": 0.833333,
                "scale_y": 0.833333,
            },
        )

    monkeypatch.setattr(server_core, "capture_screen", fake_scaled_capture)
    res = asyncio.run(
        server.mcp.call_tool(
            "act",
            {"actions": [{"type": "wait", "ms": 0}], "screenshot": True, "settle_ms": 0},
        )
    )
    payload = json.loads(res[1].text)
    assert payload["image"]["scale_x"] == pytest.approx(0.833333)
    assert payload["image"]["scale_y"] == pytest.approx(0.833333)


def test_act_enforces_total_batch_duration_budget(mocked_server):
    _, input_client, _ = mocked_server

    # 3 x 10000ms wait = 30000ms > 24000ms -> rejected before any execution!
    with pytest.raises(Exception, match="exceeds 24000ms budget"):
        asyncio.run(
            server.mcp.call_tool(
                "act",
                {
                    "actions": [
                        {"type": "wait", "ms": 10000},
                        {"type": "wait", "ms": 10000},
                        {"type": "wait", "ms": 5000},
                    ],
                    "screenshot": False,
                    "settle_ms": 0,
                },
            )
        )
    input_client.execute_batch.assert_not_called()

    # Summed drag + hold_key + wait + settle_ms > 24000ms -> rejected!
    with pytest.raises(Exception, match="exceeds 24000ms budget"):
        asyncio.run(
            server.mcp.call_tool(
                "act",
                {
                    "actions": [
                        {"type": "drag", "path": [{"x": 0, "y": 0}, {"x": 10, "y": 10}], "duration_ms": 10000},
                        {"type": "hold_key", "key": "space", "duration_ms": 10000},
                        {"type": "wait", "ms": 2000},
                    ],
                    "screenshot": False,
                    "settle_ms": 3000,
                },
            )
        )
    input_client.execute_batch.assert_not_called()

    # Exactly 24000ms total planned duration is accepted (mocked execute_batch returns instantly).
    res = asyncio.run(
        server.mcp.call_tool(
            "act",
            {
                "actions": [
                    {"type": "wait", "ms": 10000},
                    {"type": "hold_key", "key": "a", "duration_ms": 10000},
                    {"type": "wait", "ms": 4000},
                ],
                "screenshot": False,
                "settle_ms": 0,
            },
        )
    )
    assert json.loads(res[0].text)["ok"] is True


def test_async_tools_do_not_block_event_loop(mocked_server):
    """Blocking IPC/input work runs in worker threads so the asyncio loop keeps ticking."""
    _, input_client, _ = mocked_server

    def slow_batch(actions, cs):
        time.sleep(0.08)
        return {"ok": True, "executed": len(actions), "total": len(actions), "elapsed_ms": 80.0}

    input_client.execute_batch.side_effect = slow_batch

    async def _run():
        ticks = 0

        async def ticker():
            nonlocal ticks
            for _ in range(5):
                await asyncio.sleep(0.01)
                ticks += 1

        tick_task = asyncio.create_task(ticker())
        res = await server.mcp.call_tool(
            "act",
            {"actions": [{"type": "wait", "ms": 1}], "screenshot": False, "settle_ms": 0},
        )
        await tick_task
        return ticks, json.loads(res[0].text)

    ticks, payload = asyncio.run(_run())
    assert payload["ok"] is True
    assert ticks == 5


def test_act_empty_workspace_and_unavailable_workspace(mocked_server):
    ipc, _, _ = mocked_server

    # Empty workspace: active_window is None, active_workspace still clearly visible
    ipc.active_workspace.return_value = {"id": 3, "name": "3", "monitor": "HDMI-A-1", "windows": 0}
    ipc.active_window.return_value = {}
    res = asyncio.run(
        server.mcp.call_tool(
            "act",
            {"actions": [{"type": "wait", "ms": 1}], "screenshot": False, "settle_ms": 0},
        )
    )
    payload = json.loads(res[0].text)
    assert payload["ok"] is True
    assert payload["active_workspace"] == {"id": 3, "name": "3"}
    assert payload["active_window"] is None

    # Unavailable active_workspace IPC degrades gracefully to None
    ipc.active_workspace.side_effect = RuntimeError("ipc unavailable")
    res_err = asyncio.run(
        server.mcp.call_tool(
            "act",
            {"actions": [{"type": "wait", "ms": 1}], "screenshot": False, "settle_ms": 0},
        )
    )
    payload_err = json.loads(res_err[0].text)
    assert payload_err["ok"] is True
    assert payload_err["active_workspace"] is None


def test_tool_docstrings_document_keys_keywords_and_timing():
    tools = {t.name: t for t in asyncio.run(server.mcp.list_tools())}

    shot_doc = tools["screenshot"].description or ""
    assert "origin_x" in shot_doc and "origin_y" in shot_doc and "1:1" in shot_doc
    assert "active_workspace" in shot_doc
    assert "same max_dim" in shot_doc and "act()/zoom()" in shot_doc
    for tkey in TIMING_KEYS:
        assert tkey in shot_doc, f"screenshot docstring missing {tkey!r}"
    max_dim_desc = tools["screenshot"].inputSchema["properties"]["max_dim"]["description"]
    assert "If overriding max_dim, pass the same max_dim to act()/zoom()." in max_dim_desc

    zoom_doc = (tools["zoom"].description or "").lower()
    assert "~20ms" in zoom_doc and "chain" in zoom_doc and "act()" in zoom_doc and "same script" in zoom_doc
    assert "format='webp'" in zoom_doc and "quality=90" in zoom_doc and "format='png'" in zoom_doc
    for tkey in TIMING_KEYS:
        assert tkey in zoom_doc, f"zoom docstring missing {tkey!r}"
    zoom_props = tools["zoom"].inputSchema["properties"]
    assert zoom_props["format"]["default"] == "webp"
    assert zoom_props["quality"]["default"] == 90
    assert "'webp'" in zoom_props["format"]["description"] and "'png'" in zoom_props["format"]["description"]

    act_doc = tools["act"].description or ""
    for token in (
        "active_workspace",
        "active_window",
        "cursor",
        "elapsed_ms",
        "failed_index",
        "24000ms",
        "ctrl+t",
        "ctrl+l",
        "150",
        "get_state()",
        "scroll_x/scroll_y",
        "+right/-left",
        "+down/-up",
        "type.paste_combo",
        "ctrl+shift+v",
        "modifiers",
        "['ctrl','shift']",
        "mouse_down/mouse_up/scroll",
        "paired",
        "timestamp",
        "ms_since_prev_call",
        "ms_since_last_action",
    ):
        assert token in act_doc, f"act docstring missing {token!r}"

    state_doc = tools["get_state"].description or ""
    for tkey in TIMING_KEYS:
        assert tkey in state_doc, f"get_state docstring missing {tkey!r}"

    list_doc = tools["list_windows"].description or ""
    assert "{windows," in list_doc
    for tkey in TIMING_KEYS:
        assert tkey in list_doc, f"list_windows docstring missing {tkey!r}"

    hyprctl_doc = tools["hyprctl"].description or ""
    for kw in (
        "workspace",
        "launch",
        "exec",
        "binds",
        "clients",
        "monitors",
        "killactive",
        "{ok, command, output}",
        "Synchronous",
        "chain",
        "act()",
        "screenshot()",
        "same script",
    ):
        assert kw in hyprctl_doc, f"hyprctl docstring missing {kw!r}"

    focus_doc = (tools["focus_window"].description or "").lower()
    for kw in ("workspace", "switch", "focus", "synchronous", "chain", "act()", "screenshot()", "same script"):
        assert kw in focus_doc, f"focus_window docstring missing {kw!r}"


def test_act_fail_fast_propagates_failure_fields(mocked_server):
    _, input_client, _ = mocked_server
    input_client.execute_batch.side_effect = None
    input_client.execute_batch.return_value = {
        "ok": False,
        "executed": 1,
        "total": 2,
        "failed_index": 1,
        "failed_action": {"type": "keypress", "keys": ["BadKey"]},
        "error": "ERR unknown key BadKey",
        "elapsed_ms": 8.2,
    }
    res = asyncio.run(
        server.mcp.call_tool(
            "act",
            {
                "actions": [{"type": "move", "x": 10, "y": 10}, {"type": "keypress", "keys": ["BadKey"]}],
                "screenshot": True,
                "settle_ms": 0,
            },
        )
    )
    assert len(res) == 2
    assert isinstance(res[0], ImageContent)
    payload = json.loads(res[1].text)
    assert payload["ok"] is False
    assert payload["failed_index"] == 1
    assert payload["failed_action"] == {"type": "keypress", "keys": ["BadKey"]}
    assert "BadKey" in payload["error"]


def test_standalone_thin_tools(mocked_server):
    # screenshot=False by default -> [TextContent]
    r_click = asyncio.run(server.mcp.call_tool("click", {"x": 10, "y": 20, "settle_ms": 0}))
    assert len(r_click) == 1 and isinstance(r_click[0], TextContent)
    assert json.loads(r_click[0].text)["ok"] is True

    # screenshot=True -> [ImageContent, TextContent]
    r_click_img = asyncio.run(
        server.mcp.call_tool("click", {"x": 10, "y": 20, "screenshot": True, "settle_ms": 0})
    )
    assert len(r_click_img) == 2 and isinstance(r_click_img[0], ImageContent)

    r_drag = asyncio.run(
        server.mcp.call_tool(
            "drag",
            {"path": [{"x": 10, "y": 10}, {"x": 100, "y": 120}], "settle_ms": 0},
        )
    )
    assert json.loads(r_drag[0].text)["ok"] is True

    r_scroll = asyncio.run(
        server.mcp.call_tool("scroll", {"x": 200, "y": 200, "direction": "down", "amount": 4, "settle_ms": 0})
    )
    assert json.loads(r_scroll[0].text)["ok"] is True

    r_type = asyncio.run(
        server.mcp.call_tool("type_text", {"text": "hello", "settle_ms": 0})
    )
    assert json.loads(r_type[0].text)["ok"] is True

    r_key = asyncio.run(
        server.mcp.call_tool("keypress", {"keys": ["ctrl", "c"], "settle_ms": 0})
    )
    assert json.loads(r_key[0].text)["ok"] is True

    r_wait = asyncio.run(
        server.mcp.call_tool("wait", {"ms": 10, "screenshot": True})
    )
    assert len(r_wait) == 2 and isinstance(r_wait[0], ImageContent)


def test_hyprland_fast_path_tools(mocked_server):
    ipc, _, clip_state = mocked_server

    # get_state
    state_res = asyncio.run(server.mcp.call_tool("get_state", {"max_dim": 1920}))
    assert len(state_res) == 1 and isinstance(state_res[0], TextContent)
    state = json.loads(state_res[0].text)
    assert state["coord_space"]["width"] == 1920
    assert "monitors" not in state["coord_space"]
    assert state["active_workspace"]["id"] == 2
    assert state["active_window"]["address"] == "0x55aa01"
    assert state["monitors"][0]["logical_rect"] == {"x": 0.0, "y": 0.0, "width": 3840.0, "height": 2160.0}
    assert state["cursor"]["x"] == 960

    # list_windows
    wins_res = asyncio.run(server.mcp.call_tool("list_windows", {"max_dim": 1920}))
    wins_payload = json.loads(wins_res[0].text)
    _assert_valid_timing(wins_payload)
    wins = wins_payload["windows"]
    assert len(wins) == 2
    assert wins[0]["focused"] is True
    assert wins[0]["rect"]["center"] == [500, 300]
    assert wins[0]["logical_rect"] == {"x": 200.0, "y": 100.0, "width": 1600.0, "height": 1000.0}
    assert wins[1]["focused"] is False
    assert wins[1]["fullscreen"] is True

    # focus_window (default max_dim + explicit max_dim)
    f_res = asyncio.run(server.mcp.call_tool("focus_window", {"address": "0x55aa02"}))
    f_data = json.loads(f_res[0].text)
    _assert_valid_timing(f_data)
    assert f_data["ok"] is True
    assert f_data["selector"] == "address:0x55aa02"
    assert f_data["active_window"]["rect"] == {
        "x": 100,
        "y": 50,
        "width": 800,
        "height": 500,
        "center": [500, 300],
    }
    ipc.dispatch.assert_called_with("focuswindow", "address:0x55aa02")

    f_unscaled = asyncio.run(
        server.mcp.call_tool("focus_window", {"address": "0x55aa02", "max_dim": 0})
    )
    assert json.loads(f_unscaled[0].text)["active_window"]["rect"] == {
        "x": 200,
        "y": 100,
        "width": 1600,
        "height": 1000,
        "center": [1000, 600],
    }

    f_half = asyncio.run(
        server.mcp.call_tool("focus_window", {"address": "0x55aa02", "max_dim": 960})
    )
    assert json.loads(f_half[0].text)["active_window"]["rect"] == {
        "x": 50,
        "y": 25,
        "width": 400,
        "height": 250,
        "center": [250, 150],
    }

    # FastMCP pre_parse_json regression: JSON-shaped and "null" title/class regex strings pass verbatim
    for literal in ("null", '{"a":1}', "[1,2]"):
        f_lit = json.loads(
            asyncio.run(server.mcp.call_tool("focus_window", {"title_regex": literal}))[0].text
        )
        assert f_lit["ok"] is True
        assert f_lit["selector"] == f"title:{literal}"
        ipc.dispatch.assert_called_with("focuswindow", f"title:{literal}")

    with pytest.raises(Exception, match="exactly one selector"):
        asyncio.run(server.mcp.call_tool("focus_window", {}))
    with pytest.raises(Exception, match="exactly one selector"):
        asyncio.run(server.mcp.call_tool("focus_window", {"address": "0x1", "pid": 5}))

    # hyprctl: dispatch ok vs dispatch error (case-insensitive)
    ipc.raw.return_value = "ok\n"
    h1 = json.loads(asyncio.run(server.mcp.call_tool("hyprctl", {"command": "dispatch workspace 3"}))[0].text)
    assert _strip_timing(h1) == {"ok": True, "command": "dispatch workspace 3", "output": "ok\n"}
    ipc.raw.assert_called_with("dispatch workspace 3")

    ipc.raw.return_value = 'Invalid dispatcher, requested "bogus" does not exist'
    h_err = json.loads(asyncio.run(server.mcp.call_tool("hyprctl", {"command": "dispatch bogus 1"}))[0].text)
    _assert_valid_timing(h_err)
    assert h_err["ok"] is False
    assert h_err["command"] == "dispatch bogus 1"
    assert "Invalid dispatcher" in h_err["output"]

    h_err_upper = json.loads(
        asyncio.run(server.mcp.call_tool("hyprctl", {"command": "DISPATCH bogus 2"}))[0].text
    )
    assert h_err_upper["ok"] is False

    # hyprctl: j/ JSON auto-parse + raw fallback on invalid JSON
    ipc.raw.return_value = json.dumps([{"id": 1, "name": "1"}, {"id": 2, "name": "2"}])
    h2 = json.loads(asyncio.run(server.mcp.call_tool("hyprctl", {"command": "workspaces -j"}))[0].text)
    assert _strip_timing(h2) == {
        "ok": True,
        "command": "j/workspaces",
        "output": [{"id": 1, "name": "1"}, {"id": 2, "name": "2"}],
    }
    ipc.raw.assert_called_with("j/workspaces")

    ipc.raw.return_value = json.dumps([{"modmask": 8, "key": "2"}])
    h_binds = json.loads(asyncio.run(server.mcp.call_tool("hyprctl", {"command": "j/binds"}))[0].text)
    assert _strip_timing(h_binds) == {
        "ok": True,
        "command": "j/binds",
        "output": [{"modmask": 8, "key": "2"}],
    }

    ipc.raw.return_value = "[]"
    h_upper_j = json.loads(asyncio.run(server.mcp.call_tool("hyprctl", {"command": "J/clients"}))[0].text)
    assert _strip_timing(h_upper_j) == {"ok": True, "command": "j/clients", "output": []}

    ipc.raw.return_value = "unknown request"
    h_bad_json = json.loads(asyncio.run(server.mcp.call_tool("hyprctl", {"command": "j/badquery"}))[0].text)
    assert _strip_timing(h_bad_json) == {"ok": True, "command": "j/badquery", "output": "unknown request"}

    # clipboard: basic get/set/clear + FastMCP pre_parse_json regression for JSON / "null" / empty strings
    c_get = json.loads(asyncio.run(server.mcp.call_tool("clipboard", {"action": "get"}))[0].text)
    assert _strip_timing(c_get) == {"ok": True, "action": "get", "text": "initial clip"}

    for payload_str in ("abc", '{"a":1}', "[1,2]", "null", ""):
        c_set = json.loads(
            asyncio.run(server.mcp.call_tool("clipboard", {"action": "set", "text": payload_str}))[0].text
        )
        assert _strip_timing(c_set) == {"ok": True, "action": "set", "length": len(payload_str)}
        assert clip_state["value"] == payload_str
        c_readback = json.loads(asyncio.run(server.mcp.call_tool("clipboard", {"action": "get"}))[0].text)
        assert _strip_timing(c_readback) == {"ok": True, "action": "get", "text": payload_str}

    c_clr = json.loads(asyncio.run(server.mcp.call_tool("clipboard", {"action": "clear"}))[0].text)
    assert _strip_timing(c_clr) == {"ok": True, "action": "clear"}
    assert clip_state["value"] == ""


# ---------------------------------------------------------------------------
# 4. Live stdio MCP Handshake Smoke Test via run-mcp.sh
# ---------------------------------------------------------------------------


def test_run_mcp_stdio_handshake():
    assert RUN_MCP.exists()
    assert os.access(RUN_MCP, os.X_OK), "run-mcp.sh must be executable"

    init_req = {
        "jsonrpc": "2.0",
        "id": 1,
        "method": "initialize",
        "params": {
            "protocolVersion": "2024-11-05",
            "capabilities": {},
            "clientInfo": {"name": "pytest", "version": "1.0"},
        },
    }
    inited_notif = {"jsonrpc": "2.0", "method": "notifications/initialized"}
    list_req = {"jsonrpc": "2.0", "id": 2, "method": "tools/list", "params": {}}

    proc = subprocess.Popen(
        [str(RUN_MCP)],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        bufsize=1,
    )
    lines: list[str] = []
    try:
        assert proc.stdin is not None and proc.stdout is not None
        proc.stdin.write(json.dumps(init_req) + "\n")
        proc.stdin.flush()
        lines.append(proc.stdout.readline())

        proc.stdin.write(json.dumps(inited_notif) + "\n" + json.dumps(list_req) + "\n")
        proc.stdin.flush()
        lines.append(proc.stdout.readline())
    finally:
        if proc.stdin is not None:
            proc.stdin.close()
        proc.wait(timeout=15)
        stderr = proc.stderr.read() if proc.stderr is not None else ""
    assert proc.returncode == 0, f"run-mcp.sh failed: stderr={stderr!r}"

    lines = [ln for ln in lines if ln.strip()]
    assert len(lines) >= 2, f"Expected >=2 JSON-RPC lines on stdout, got: {lines!r}"
    # Every line on stdout MUST be valid JSON-RPC (no stray print/log noise!).
    messages = [json.loads(ln) for ln in lines]
    by_id = {m.get("id"): m for m in messages if "id" in m}

    init_resp = by_id[1]["result"]
    assert init_resp["serverInfo"]["name"] == "hyprland"
    assert len(init_resp["instructions"]) <= 245
    for tool_name in CORE_TOOLS:
        assert tool_name in init_resp["instructions"]

    tools_resp = by_id[2]["result"]["tools"]
    assert {t["name"] for t in tools_resp} == EXPECTED_TOOLS


def test_real_coord_space_integration():
    """Verify server.py integrates cleanly with real hypr_cua.coords.CoordSpace."""
    ipc = _make_fake_ipc()
    # Include a disabled monitor to ensure it is filtered cleanly.
    ipc.monitors.return_value = [
        *SAMPLE_MONITORS,
        {
            "id": 1,
            "name": "DP-9",
            "x": 3840,
            "y": 0,
            "width": 1920,
            "height": 1080,
            "scale": 1.0,
            "transform": 0,
            "focused": False,
            "disabled": True,
        },
    ]
    server.reset_runtime()
    server.configure_runtime(ipc=ipc)
    try:
        state_res = asyncio.run(server.mcp.call_tool("get_state", {"max_dim": 1920}))
        state = json.loads(state_res[0].text)
        assert state["coord_space"]["width"] == 1920
        assert state["coord_space"]["height"] == 1080
        assert "monitors" not in state["coord_space"]
        assert len(state["monitors"]) == 1
        assert state["monitors"][0]["name"] == "HDMI-A-1"
        assert state["active_window"]["rect"]["center"] == [500, 300]
        assert state["cursor"] == {"x": 960, "y": 540, "logical_x": 1920.0, "logical_y": 1080.0}
    finally:
        server.reset_runtime()


# ---------------------------------------------------------------------------
# 5. Timing Metadata & Clock Semantics
# ---------------------------------------------------------------------------


def test_timing_metadata_present_on_all_14_tools_and_never_leaks_internal_key(mocked_server):
    ipc, input_client, _ = mocked_server
    ipc.raw.return_value = "[]"
    input_client.execute_batch.side_effect = lambda actions, cs: {
        "ok": True,
        "executed": len(actions),
        "total": len(actions),
        "elapsed_ms": 5.0,
        "_last_mutating_mono": (
            time.monotonic()
            if any(a.get("type") != "wait" for a in actions)
            else None
        ),
    }

    def _call_json(name: str, args: dict[str, Any]) -> dict[str, Any]:
        blocks = asyncio.run(server.mcp.call_tool(name, args))
        text_block = blocks[-1]
        assert isinstance(text_block, TextContent)
        payload = json.loads(text_block.text)
        _assert_valid_timing(payload)
        return payload

    # Read-only and wait-only calls before any mutating action keep ms_since_last_action=None.
    read_only_calls = [
        ("screenshot", {}),
        ("zoom", {"x": 0, "y": 0, "width": 50, "height": 50}),
        ("get_state", {}),
        ("list_windows", {}),
        ("hyprctl", {"command": "j/clients"}),
        ("clipboard", {"action": "get"}),
        ("clipboard", {"action": "set", "text": "hello"}),
        ("clipboard", {"action": "clear"}),
        ("wait", {"ms": 0}),
        ("act", {"actions": [{"type": "wait", "ms": 0}], "screenshot": False, "settle_ms": 0}),
    ]
    for idx, (tool_name, tool_args) in enumerate(read_only_calls):
        p = _call_json(tool_name, tool_args)
        if idx == 0:
            assert p["ms_since_prev_call"] is None
        else:
            assert isinstance(p["ms_since_prev_call"], int) and p["ms_since_prev_call"] >= 0
        assert p["ms_since_last_action"] is None, f"{tool_name} unexpectedly set ms_since_last_action"

    # Mutating tools populate ms_since_last_action (and never leak _last_mutating_mono).
    ipc.raw.return_value = "ok"
    mutating_calls = [
        ("click", {"x": 10, "y": 20, "settle_ms": 0}),
        ("drag", {"path": [{"x": 0, "y": 0}, {"x": 10, "y": 10}], "settle_ms": 0}),
        ("scroll", {"direction": "down", "settle_ms": 0}),
        ("type_text", {"text": "abc", "settle_ms": 0}),
        ("keypress", {"keys": ["Return"], "settle_ms": 0}),
        ("act", {"actions": [{"type": "click", "x": 1, "y": 2}], "screenshot": True, "settle_ms": 0}),
        ("focus_window", {"address": "0x55aa01"}),
        ("hyprctl", {"command": "dispatch workspace 2"}),
    ]
    for tool_name, tool_args in mutating_calls:
        p = _call_json(tool_name, tool_args)
        assert isinstance(p["ms_since_prev_call"], int) and p["ms_since_prev_call"] >= 0
        assert isinstance(p["ms_since_last_action"], int) and p["ms_since_last_action"] >= 0


def test_timing_semantics_deterministic_clock(mocked_server, monkeypatch: pytest.MonkeyPatch):
    ipc, input_client, _ = mocked_server
    now = [100.0]

    def fake_mono() -> float:
        return now[0]

    monkeypatch.setattr(server_core.time, "monotonic", fake_mono)
    server.reset_clock()

    orig_capture_screen = server_core.capture_screen
    capture_cost_s = [0.0]

    def timed_capture_screen(*args: Any, **kwargs: Any) -> Any:
        now[0] += capture_cost_s[0]
        return orig_capture_screen(*args, **kwargs)

    monkeypatch.setattr(server_core, "capture_screen", timed_capture_screen)

    async def fake_sleep(seconds: float) -> None:
        now[0] += seconds

    monkeypatch.setattr(server_core.anyio, "sleep", fake_sleep)

    def _call(name: str, args: dict[str, Any]) -> dict[str, Any]:
        blocks = asyncio.run(server.mcp.call_tool(name, args))
        payload = json.loads(blocks[-1].text)
        _assert_valid_timing(payload)
        return payload

    # 1) First call: screenshot at t=100.000
    p1 = _call("screenshot", {})
    assert p1["ms_since_prev_call"] is None
    assert p1["ms_since_last_action"] is None

    # 2) act([click], settle_ms=500, screenshot=True): click at 100.200, settle +500ms, capture +70ms -> 570ms
    now[0] = 100.200
    capture_cost_s[0] = 0.070
    input_client.execute_batch.side_effect = lambda actions, cs: {
        "ok": True,
        "executed": len(actions),
        "total": len(actions),
        "elapsed_ms": 5.0,
        "_last_mutating_mono": now[0],
    }
    p2 = _call(
        "act",
        {"actions": [{"type": "click", "x": 100, "y": 100}], "settle_ms": 500, "screenshot": True},
    )
    assert p2["ms_since_last_action"] == 570
    assert p2["ms_since_prev_call"] == 770  # 100.770 - 100.000

    # 3) act([click, wait(500)], settle_ms=150, screenshot=True):
    #    click finishes at 101.000, wait(500) advances to 101.500, settle +150ms, capture +70ms -> 720ms!
    now[0] = 101.000

    def batch_click_then_wait(actions: list[dict[str, Any]], cs: Any) -> dict[str, Any]:
        click_mono = now[0]
        now[0] += 0.500  # simulates wait(500)
        return {
            "ok": True,
            "executed": len(actions),
            "total": len(actions),
            "elapsed_ms": 505.0,
            "_last_mutating_mono": click_mono,
        }

    input_client.execute_batch.side_effect = batch_click_then_wait
    p3 = _call(
        "act",
        {
            "actions": [{"type": "click", "x": 50, "y": 50}, {"type": "wait", "ms": 500}],
            "settle_ms": 150,
            "screenshot": True,
        },
    )
    assert p3["ms_since_last_action"] == 720  # 101.720 - 101.000 (NOT 220!)
    assert p3["ms_since_prev_call"] == 950  # 101.720 - 100.770

    # 4) Pure wait-only act([wait(1000)], screenshot=True) does NOT reset _last_action_mono
    now[0] = 102.000

    def batch_wait_only(actions: list[dict[str, Any]], cs: Any) -> dict[str, Any]:
        now[0] += 1.000
        return {
            "ok": True,
            "executed": len(actions),
            "total": len(actions),
            "elapsed_ms": 1000.0,
            "_last_mutating_mono": None,
        }

    input_client.execute_batch.side_effect = batch_wait_only
    p4 = _call(
        "act",
        {"actions": [{"type": "wait", "ms": 1000}], "settle_ms": 0, "screenshot": True},
    )
    assert p4["ms_since_last_action"] == 2070  # 103.070 - 101.000
    assert p4["ms_since_prev_call"] == 1350  # 103.070 - 101.720

    # 5) Standalone wait(500) also does NOT reset _last_action_mono
    input_client.execute_batch.side_effect = lambda actions, cs: (
        now.__setitem__(0, now[0] + 0.500)
        or {"ok": True, "executed": 1, "total": 1, "elapsed_ms": 500.0, "_last_mutating_mono": None}
    )
    p5 = _call("wait", {"ms": 500, "screenshot": False})
    assert p5["ms_since_last_action"] == 2570  # 103.570 - 101.000
    assert p5["ms_since_prev_call"] == 500

    # 6) Read-only screenshot / zoom / get_state / list_windows / hyprctl j/... / clipboard keep _last_action_mono
    capture_cost_s[0] = 0.0
    for offset, (tname, targs) in enumerate(
        [
            ("screenshot", {}),
            ("zoom", {"x": 10, "y": 10, "width": 50, "height": 50}),
            ("get_state", {}),
            ("list_windows", {}),
            ("hyprctl", {"command": "j/monitors"}),
            ("clipboard", {"action": "get"}),
            ("clipboard", {"action": "set", "text": "x"}),
            ("clipboard", {"action": "clear"}),
        ],
        start=1,
    ):
        ipc.raw.return_value = "[]"
        now[0] = 103.570 + offset * 0.100
        pr = _call(tname, targs)
        assert pr["ms_since_prev_call"] == 100
        assert pr["ms_since_last_action"] == 2570 + offset * 100

    # 7) Failed focus_window does NOT reset _last_action_mono; successful focus_window DOES
    ipc.dispatch.return_value = "No such window found"
    now[0] = 105.000
    p_focus_fail = _call("focus_window", {"address": "0xdead"})
    assert p_focus_fail["ok"] is False
    assert p_focus_fail["ms_since_last_action"] == 4000  # still 105.000 - 101.000

    ipc.dispatch.return_value = "ok"
    now[0] = 105.250
    p_focus_ok = _call("focus_window", {"address": "0x55aa01"})
    assert p_focus_ok["ok"] is True
    assert p_focus_ok["ms_since_last_action"] == 0

    now[0] = 105.600
    p_after_focus = _call("screenshot", {})
    assert p_after_focus["ms_since_last_action"] == 350
    assert p_after_focus["ms_since_prev_call"] == 350

    # 8) Failed hyprctl dispatch does NOT reset _last_action_mono; successful dispatch DOES
    ipc.raw.return_value = "Invalid dispatcher"
    now[0] = 105.800
    p_disp_fail = _call("hyprctl", {"command": "dispatch bogus 1"})
    assert p_disp_fail["ok"] is False
    assert p_disp_fail["ms_since_last_action"] == 550  # 105.800 - 105.250

    ipc.raw.return_value = "ok\n"
    now[0] = 106.000
    p_disp_ok = _call("hyprctl", {"command": "dispatch workspace 3"})
    assert p_disp_ok["ok"] is True
    assert p_disp_ok["ms_since_last_action"] == 0

    now[0] = 106.420
    p_after_disp = _call("get_state", {})
    assert p_after_disp["ms_since_last_action"] == 420
    assert p_after_disp["ms_since_prev_call"] == 420


def test_timing_real_input_client_click_wait_settle_integration(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
):
    """End-to-end server + real InputClient verification of [click, wait] + settle_ms timing."""
    daemon = tmp_path / "mock-hypr-input"
    daemon.write_text(
        textwrap.dedent(
            f"""\
            #!{sys.executable}
            import sys, time
            sys.stdout.write("READY\\n")
            sys.stdout.flush()
            for raw in sys.stdin:
                cmd = raw.strip()
                if not cmd:
                    continue
                if cmd == "QUIT":
                    sys.stdout.write("OK\\n")
                    sys.stdout.flush()
                    sys.exit(0)
                if cmd.startswith("SLEEP "):
                    ms = int(cmd.split()[1])
                    if ms > 0:
                        time.sleep(ms / 1000.0)
                sys.stdout.write("OK\\n")
                sys.stdout.flush()
            """
        ),
        encoding="utf-8",
    )
    daemon.chmod(daemon.stat().st_mode | stat.S_IEXEC)

    ipc = _make_fake_ipc()
    real_client = InputClient(ipc, binary_path=daemon)

    def fake_capture(_ipc, cs, **kwargs):
        return FakeCaptureResult(
            data=b"IMG",
            mime_type="image/webp",
            format="webp",
            width=cs.width,
            height=cs.height,
            metadata={"width": cs.width, "height": cs.height, "format": "webp", "mime_type": "image/webp", "bytes": 3, "capture_ms": 5.0},
        )

    server.reset_runtime()
    server.configure_runtime(ipc=ipc, input_client=real_client)
    monkeypatch.setattr(server_core, "capture_screen", fake_capture)
    try:
        res = asyncio.run(
            server.mcp.call_tool(
                "act",
                {
                    "actions": [{"type": "click", "x": 100, "y": 100}, {"type": "wait", "ms": 70}],
                    "settle_ms": 60,
                    "screenshot": True,
                },
            )
        )
        payload = json.loads(res[1].text)
        _assert_valid_timing(payload)
        assert payload["ok"] is True
        assert payload["ms_since_prev_call"] is None
        # click finished before wait(70) + settle_ms(60) -> >= 115ms elapsed
        assert payload["ms_since_last_action"] >= 115

        # Wait-only act preserves the prior click timestamp
        res2 = asyncio.run(
            server.mcp.call_tool(
                "act",
                {"actions": [{"type": "wait", "ms": 50}], "settle_ms": 0, "screenshot": False},
            )
        )
        payload2 = json.loads(res2[0].text)
        _assert_valid_timing(payload2)
        assert payload2["ms_since_prev_call"] >= 40
        assert payload2["ms_since_last_action"] >= payload["ms_since_last_action"] + 40
    finally:
        server.reset_runtime()
