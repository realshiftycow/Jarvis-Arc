"""Pydantic schemas for Hyprland computer-use MCP actions and parameters.

Some MCP clients (such as Codex) strip `default`, `minimum`, `maximum`,
and `discriminator` when rendering TypeScript and OpenAI JSON Schemas, and
collapses oversized union schemas to `unknown`. Field descriptions therefore
stay concise while explicitly stating defaults, options/ranges, units, and
canonical coordinate space; `Action` uses plain `Union` (`anyOf`, never `oneOf`)
with required `Literal` `type` tags.
"""

from __future__ import annotations

import os
from typing import Any, Literal, Optional, Union

from pydantic import BaseModel, ConfigDict, Field, GetJsonSchemaHandler, model_validator
from pydantic.json_schema import JsonSchemaValue
from pydantic_core import CoreSchema

Button = Literal["left", "right", "middle"]
ScrollDirection = Literal["up", "down", "left", "right"]
TypeMethod = Literal["auto", "keyboard", "clipboard"]
ImageFormat = Literal["webp", "jpeg", "png"]
ClipboardAction = Literal["get", "set", "clear"]


def get_default_max_dim() -> int:
    """Read default canonical coordinate space max dimension from HYPR_CUA_MAX_DIM."""
    raw = os.environ.get("HYPR_CUA_MAX_DIM", "1920")
    try:
        value = int(raw)
        return value if value >= 0 else 1920
    except ValueError:
        return 1920


DEFAULT_MAX_DIM: int = get_default_max_dim()


class _ActionModel(BaseModel):
    """Base model for action schemas with compact, Codex-safe JSON Schema output.

    Unwraps `anyOf: [T, {"type": "null"}]` on optional (non-required) properties
    into `T` so Codex's TypeScript renderer keeps the full 14-variant Action union
    under its declaration budget instead of collapsing branches to `unknown`.
    Runtime validation still accepts both omitted fields and explicit `None`.
    """

    model_config = ConfigDict(extra="forbid")

    @classmethod
    def __get_pydantic_json_schema__(
        cls,
        core_schema: CoreSchema,
        handler: GetJsonSchemaHandler,
    ) -> JsonSchemaValue:
        schema = handler(core_schema)
        resolved = handler.resolve_ref_schema(schema)
        required = set(resolved.get("required", ()))
        props = resolved.get("properties")
        if isinstance(props, dict):
            for name, prop in props.items():
                if name in required or not isinstance(prop, dict):
                    continue
                any_of = prop.get("anyOf")
                if isinstance(any_of, list) and len(any_of) == 2 and {"type": "null"} in any_of:
                    non_null = next((branch for branch in any_of if branch != {"type": "null"}), None)
                    if isinstance(non_null, dict):
                        prop.pop("anyOf")
                        for k, v in non_null.items():
                            prop.setdefault(k, v)
        return schema


class Point(_ActionModel):
    """2D point in canonical screenshot coordinates."""

    x: int = Field(..., description="Canonical X px (screenshot coords).")
    y: int = Field(..., description="Canonical Y px (screenshot coords).")


class ClickAction(_ActionModel):
    """Move to canonical (x, y) and click."""

    type: Literal["click"] = Field(..., description="Action type: 'click'.")
    x: int = Field(..., description="Canonical X px (screenshot coords).")
    y: int = Field(..., description="Canonical Y px (screenshot coords).")
    button: Button = Field(default="left", description="Button: left|right|middle (default 'left').")
    count: int = Field(default=1, ge=1, le=3, description="Clicks 1..3 (default 1).")
    modifiers: Optional[list[str]] = Field(
        default=None,
        description="Held modifier keys e.g. ['ctrl','shift'] (default none).",
    )


class DoubleClickAction(_ActionModel):
    """Move to canonical (x, y) and double-click."""

    type: Literal["double_click"] = Field(..., description="Action type: 'double_click'.")
    x: int = Field(..., description="Canonical X px (screenshot coords).")
    y: int = Field(..., description="Canonical Y px (screenshot coords).")
    button: Button = Field(default="left", description="Button: left|right|middle (default 'left').")
    modifiers: Optional[list[str]] = Field(
        default=None,
        description="Held modifier keys e.g. ['ctrl'] (default none).",
    )


class TripleClickAction(_ActionModel):
    """Move to canonical (x, y) and triple-click."""

    type: Literal["triple_click"] = Field(..., description="Action type: 'triple_click'.")
    x: int = Field(..., description="Canonical X px (screenshot coords).")
    y: int = Field(..., description="Canonical Y px (screenshot coords).")
    button: Button = Field(default="left", description="Button: left|right|middle (default 'left').")
    modifiers: Optional[list[str]] = Field(
        default=None,
        description="Held modifier keys (default none).",
    )


class MoveAction(_ActionModel):
    """Move cursor to canonical (x, y)."""

    type: Literal["move"] = Field(..., description="Action type: 'move'.")
    x: int = Field(..., description="Canonical X px (screenshot coords).")
    y: int = Field(..., description="Canonical Y px (screenshot coords).")


class MouseDownAction(_ActionModel):
    """Press and hold mouse button."""

    type: Literal["mouse_down"] = Field(..., description="Action type: 'mouse_down'.")
    x: Optional[int] = Field(default=None, description="Optional canonical X px (pair with y; default current).")
    y: Optional[int] = Field(default=None, description="Optional canonical Y px (pair with x; default current).")
    button: Button = Field(default="left", description="Button: left|right|middle (default 'left').")
    modifiers: Optional[list[str]] = Field(default=None, description="Held modifier keys (default none).")

    @model_validator(mode="after")
    def _validate_xy_pair(self) -> MouseDownAction:
        if (self.x is None) != (self.y is None):
            raise ValueError("x and y must both be provided together")
        return self


class MouseUpAction(_ActionModel):
    """Release mouse button."""

    type: Literal["mouse_up"] = Field(..., description="Action type: 'mouse_up'.")
    x: Optional[int] = Field(default=None, description="Optional canonical X px (pair with y; default current).")
    y: Optional[int] = Field(default=None, description="Optional canonical Y px (pair with x; default current).")
    button: Button = Field(default="left", description="Button: left|right|middle (default 'left').")

    @model_validator(mode="after")
    def _validate_xy_pair(self) -> MouseUpAction:
        if (self.x is None) != (self.y is None):
            raise ValueError("x and y must both be provided together")
        return self


class DragAction(_ActionModel):
    """Smooth drag along canonical waypoints."""

    type: Literal["drag"] = Field(..., description="Action type: 'drag'.")
    path: list[Point] = Field(..., min_length=2, description="Canonical waypoints [{x,y},...] len>=2.")
    button: Button = Field(default="left", description="Button: left|right|middle (default 'left').")
    modifiers: Optional[list[str]] = Field(default=None, description="Held modifier keys (default none).")
    duration_ms: int = Field(default=150, ge=0, le=10000, description="Duration ms 0..10000 (default 150).")


class ScrollAction(_ActionModel):
    """Scroll wheel at optional canonical (x, y)."""

    type: Literal["scroll"] = Field(..., description="Action type: 'scroll'.")
    x: Optional[int] = Field(default=None, description="Optional canonical X px (pair with y; default current).")
    y: Optional[int] = Field(default=None, description="Optional canonical Y px (pair with x; default current).")
    direction: Optional[ScrollDirection] = Field(
        default=None,
        description="Direction: up|down|left|right (or use scroll_x/scroll_y; default none).",
    )
    amount: int = Field(default=3, ge=1, le=100, description="Wheel clicks 1..100 when direction set (default 3).")
    scroll_x: Optional[int] = Field(default=None, description="Horizontal delta px (+right/-left; default none).")
    scroll_y: Optional[int] = Field(default=None, description="Vertical delta px (+down/-up; default none).")
    modifiers: Optional[list[str]] = Field(default=None, description="Held modifiers e.g. ['ctrl'] (default none).")

    @model_validator(mode="after")
    def _validate_scroll(self) -> ScrollAction:
        if (self.x is None) != (self.y is None):
            raise ValueError("x and y must both be provided together")
        if self.direction is None and self.scroll_x is None and self.scroll_y is None:
            raise ValueError("scroll requires either 'direction' or at least one of 'scroll_x'/'scroll_y'")
        return self


class TypeAction(_ActionModel):
    """Type UTF-8 text into focused window."""

    type: Literal["type"] = Field(..., description="Action type: 'type'.")
    text: str = Field(..., description="Literal UTF-8 text to type.")
    method: TypeMethod = Field(
        default="auto",
        description="Method: auto|keyboard|clipboard (default 'auto').",
    )
    paste_combo: Optional[str] = Field(
        default=None,
        description="Clipboard paste chord override e.g. 'ctrl+shift+v' (default auto).",
    )


class KeypressAction(_ActionModel):
    """Press and release a key or chord."""

    type: Literal["keypress"] = Field(..., description="Action type: 'keypress'.")
    keys: list[str] = Field(
        ...,
        min_length=1,
        description="Key chord len>=1 e.g. ['ctrl','l'] or ['Return'].",
    )


class KeyDownAction(_ActionModel):
    """Press and hold a single key."""

    type: Literal["key_down"] = Field(..., description="Action type: 'key_down'.")
    key: str = Field(..., min_length=1, description="Key name/alias to press and hold.")


class KeyUpAction(_ActionModel):
    """Release a held key."""

    type: Literal["key_up"] = Field(..., description="Action type: 'key_up'.")
    key: str = Field(..., min_length=1, description="Key name/alias to release.")


class HoldKeyAction(_ActionModel):
    """Hold key for duration_ms then release."""

    type: Literal["hold_key"] = Field(..., description="Action type: 'hold_key'.")
    key: str = Field(..., min_length=1, description="Key name/alias to hold.")
    duration_ms: int = Field(default=200, ge=0, le=10000, description="Hold ms 0..10000 (default 200).")


class WaitAction(_ActionModel):
    """Pause for ms milliseconds."""

    type: Literal["wait"] = Field(..., description="Action type: 'wait'.")
    ms: int = Field(
        default=500,
        ge=0,
        le=10000,
        description="Sleep ms 0..10000 (default 500; use ~150 after ctrl+t/ctrl+l before type).",
    )


# Plain Union (no Field(discriminator=...)) so Pydantic emits `anyOf`, never `oneOf`.
Action = Union[
    ClickAction,
    DoubleClickAction,
    TripleClickAction,
    MoveAction,
    MouseDownAction,
    MouseUpAction,
    DragAction,
    ScrollAction,
    TypeAction,
    KeypressAction,
    KeyDownAction,
    KeyUpAction,
    HoldKeyAction,
    WaitAction,
]
