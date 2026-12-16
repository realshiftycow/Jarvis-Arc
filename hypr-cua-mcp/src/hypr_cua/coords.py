"""Multi-monitor, HiDPI, and transform-aware coordinate mapping for Hyprland."""

from __future__ import annotations

import math
from dataclasses import dataclass
from typing import Any, Mapping, Sequence

VIRTUAL_POINTER_SCALE = 1000
MAX_PIXELS = 8_000_000


def cap_dimensions(width: int, height: int, max_pixels: int = MAX_PIXELS) -> tuple[int, int]:
    """Clamp (width, height) proportionally so width * height <= max_pixels."""
    w = max(1, int(width))
    h = max(1, int(height))
    if w * h <= max_pixels:
        return (w, h)
    factor = math.sqrt(max_pixels / float(w * h))
    out_w = max(1, int(math.floor(w * factor)))
    out_h = max(1, int(math.floor(h * factor)))
    while out_w * out_h > max_pixels and out_w > 1:
        out_w -= 1
    return (out_w, out_h)


@dataclass(frozen=True)
class MonitorBox:
    """Logical and physical geometry of a single active Hyprland monitor."""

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

    @property
    def x2(self) -> float:
        return self.x + self.logical_w

    @property
    def y2(self) -> float:
        return self.y + self.logical_h

    @classmethod
    def from_dict(cls, data: Mapping[str, Any]) -> MonitorBox:
        scale_raw = float(data.get("scale") or 1.0)
        scale = scale_raw if scale_raw > 0 else 1.0
        phys_w = int(data["width"])
        phys_h = int(data["height"])
        transform = int(data.get("transform", 0))

        raw_lw = data.get("logical_width")
        raw_lh = data.get("logical_height")
        if raw_lw is not None and raw_lh is not None and float(raw_lw) > 0 and float(raw_lh) > 0:
            logical_w = float(raw_lw)
            logical_h = float(raw_lh)
        else:
            logical_w = phys_w / scale
            logical_h = phys_h / scale
            if transform % 2 == 1:
                logical_w, logical_h = logical_h, logical_w

        return cls(
            name=str(data["name"]),
            x=float(data.get("x", 0)),
            y=float(data.get("y", 0)),
            phys_w=phys_w,
            phys_h=phys_h,
            logical_w=logical_w,
            logical_h=logical_h,
            scale=scale,
            transform=transform,
            focused=bool(data.get("focused", False)),
        )


@dataclass(frozen=True)
class CoordSpace:
    """Mapping between canonical screenshot coordinates, global logical coordinates,
    and Hyprland's zwlr_virtual_pointer_v1 absolute coordinate space.
    """

    monitors: tuple[MonitorBox, ...]
    min_x: float
    min_y: float
    max_x: float
    max_y: float
    logical_width: float
    logical_height: float
    scale: float
    width: int
    height: int
    max_dim: int

    @classmethod
    def from_monitors(
        cls,
        monitors: Sequence[Mapping[str, Any]],
        max_dim: int = 1920,
    ) -> CoordSpace:
        active = [
            MonitorBox.from_dict(m)
            for m in monitors
            if not m.get("disabled", False)
        ]
        if not active:
            raise ValueError("No active monitors found in monitor list")

        min_x = min(m.x for m in active)
        min_y = min(m.y for m in active)
        max_x = max(m.x2 for m in active)
        max_y = max(m.y2 for m in active)

        logical_w = max_x - min_x
        logical_h = max_y - min_y
        if logical_w <= 0 or logical_h <= 0:
            raise ValueError(
                f"Invalid monitor union logical dimensions: {logical_w}x{logical_h}"
            )

        scale = min(1.0, max_dim / max(logical_w, logical_h)) if max_dim > 0 else 1.0
        width = max(1, round(logical_w * scale))
        height = max(1, round(logical_h * scale))
        if width * height > MAX_PIXELS:
            width, height = cap_dimensions(width, height, MAX_PIXELS)
            scale = min(width / logical_w, height / logical_h)

        return cls(
            monitors=tuple(active),
            min_x=min_x,
            min_y=min_y,
            max_x=max_x,
            max_y=max_y,
            logical_width=logical_w,
            logical_height=logical_h,
            scale=scale,
            width=width,
            height=height,
            max_dim=max_dim,
        )

    @property
    def _scale_x(self) -> float:
        return self.width / self.logical_width

    @property
    def _scale_y(self) -> float:
        return self.height / self.logical_height

    def canonical_to_logical(self, cx: float, cy: float) -> tuple[float, float]:
        """Convert canonical screenshot pixel coords to Hyprland global logical coords."""
        lx = self.min_x + (float(cx) / self._scale_x)
        ly = self.min_y + (float(cy) / self._scale_y)
        return (lx, ly)

    def logical_to_canonical(self, lx: float, ly: float) -> tuple[float, float]:
        """Convert Hyprland global logical coords to canonical screenshot pixel coords."""
        cx = (float(lx) - self.min_x) * self._scale_x
        cy = (float(ly) - self.min_y) * self._scale_y
        return (cx, cy)

    def logical_rect_to_canonical(
        self,
        x: float,
        y: float,
        w: float,
        h: float,
    ) -> dict[str, Any]:
        """Convert a logical rectangle to integer canonical rect + center."""
        cx1, cy1 = self.logical_to_canonical(x, y)
        cx2, cy2 = self.logical_to_canonical(x + w, y + h)
        rx = round(cx1)
        ry = round(cy1)
        rw = max(0, round(cx2 - cx1))
        rh = max(0, round(cy2 - cy1))
        center_x = round((cx1 + cx2) / 2.0)
        center_y = round((cy1 + cy2) / 2.0)
        return {
            "x": rx,
            "y": ry,
            "width": rw,
            "height": rh,
            "center": [center_x, center_y],
        }

    def canonical_to_virtual_pointer(self, cx: float, cy: float) -> tuple[int, int, int, int]:
        """Convert canonical coords to zwlr_virtual_pointer_v1 motion_absolute args.

        Matches Hyprland's CPointerManager::warpAbsolute over the union logical box
        using K=1000 for sub-pixel accuracy under fractional scaling.
        Returns (vx, vy, x_extent, y_extent) clamped to [0, extent].
        """
        lx, ly = self.canonical_to_logical(cx, cy)
        x_extent = max(1, round(self.logical_width * VIRTUAL_POINTER_SCALE))
        y_extent = max(1, round(self.logical_height * VIRTUAL_POINTER_SCALE))
        vx = round((lx - self.min_x) * VIRTUAL_POINTER_SCALE)
        vy = round((ly - self.min_y) * VIRTUAL_POINTER_SCALE)
        vx = max(0, min(x_extent, vx))
        vy = max(0, min(y_extent, vy))
        return (vx, vy, x_extent, y_extent)

    def monitor_by_name(self, name: str) -> MonitorBox:
        for m in self.monitors:
            if m.name == name:
                return m
        available = [m.name for m in self.monitors]
        raise KeyError(f"Unknown monitor {name!r}; available monitors: {available}")

    def to_dict(self) -> dict[str, Any]:
        return {
            "width": self.width,
            "height": self.height,
            "scale": round(self.scale, 6),
            "max_dim": self.max_dim,
            "logical_origin": [self.min_x, self.min_y],
            "logical_size": [self.logical_width, self.logical_height],
        }
