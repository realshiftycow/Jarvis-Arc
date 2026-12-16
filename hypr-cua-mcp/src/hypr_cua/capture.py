"""Fast grim + Pillow screenshot and zoom capture pipeline."""

from __future__ import annotations

import io
import math
import subprocess
import time
from dataclasses import dataclass
from typing import Any

from PIL import Image as PILImage, ImageDraw, ImageFont

from .coords import MAX_PIXELS, CoordSpace, cap_dimensions

WEBP_METHOD = 2  # ~2.5x faster than method=4 at virtually identical 1080p size

_MIME_TYPES = {
    "webp": "image/webp",
    "jpeg": "image/jpeg",
    "png": "image/png",
}

_FONT_CANDIDATES = (
    "/usr/share/fonts/TTF/DejaVuSansMono-Bold.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSansMono-Bold.ttf",
    "/usr/share/fonts/dejavu/DejaVuSansMono-Bold.ttf",
)


@dataclass
class CaptureResult:
    """Encoded screenshot image plus coordinate/timing metadata."""

    data: bytes
    mime_type: str
    format: str
    width: int
    height: int
    metadata: dict[str, Any]


def _normalize_format(fmt: str) -> str:
    low = (fmt or "webp").strip().lower()
    if low == "jpg":
        low = "jpeg"
    if low not in _MIME_TYPES:
        raise ValueError(f"Unsupported image format {fmt!r}; expected one of: webp, jpeg, png")
    return low


def _load_overlay_font(size: int = 14) -> ImageFont.FreeTypeFont | ImageFont.ImageFont:
    for path in _FONT_CANDIDATES:
        try:
            return ImageFont.truetype(path, size)
        except OSError:
            continue
    return ImageFont.load_default()


def _apply_overlays(
    img: PILImage.Image,
    *,
    origin_x: float,
    origin_y: float,
    scale_x: float,
    scale_y: float,
    grid: int,
    mark: tuple[int, int] | None,
) -> PILImage.Image:
    if grid <= 0 and mark is None:
        return img

    base = img.convert("RGBA")
    overlay = PILImage.new("RGBA", base.size, (0, 0, 0, 0))
    draw = ImageDraw.Draw(overlay)
    font = _load_overlay_font(14)
    out_w, out_h = base.size

    if grid > 0 and scale_x > 0 and scale_y > 0:
        canon_w = out_w / scale_x
        canon_h = out_h / scale_y

        gx = math.ceil(origin_x / grid) * grid
        while gx < origin_x + canon_w:
            px = round((gx - origin_x) * scale_x)
            if 0 <= px < out_w:
                major = (gx % (grid * 5) == 0)
                draw.line(
                    [(px, 0), (px, out_h)],
                    fill=(255, 0, 255, 110 if major else 50),
                    width=1,
                )
                if major:
                    draw.text(
                        (px + 2, 2),
                        str(int(gx)),
                        fill=(255, 0, 255, 230),
                        font=font,
                        stroke_width=2,
                        stroke_fill=(0, 0, 0, 230),
                    )
            gx += grid

        gy = math.ceil(origin_y / grid) * grid
        while gy < origin_y + canon_h:
            py = round((gy - origin_y) * scale_y)
            if 0 <= py < out_h:
                major = (gy % (grid * 5) == 0)
                draw.line(
                    [(0, py), (out_w, py)],
                    fill=(255, 0, 255, 110 if major else 50),
                    width=1,
                )
                if major:
                    draw.text(
                        (2, py + 2),
                        str(int(gy)),
                        fill=(255, 0, 255, 230),
                        font=font,
                        stroke_width=2,
                        stroke_fill=(0, 0, 0, 230),
                    )
            gy += grid

    if mark is not None:
        mx_c, my_c = int(mark[0]), int(mark[1])
        px = round((mx_c - origin_x) * scale_x)
        py = round((my_c - origin_y) * scale_y)
        if 0 <= px < out_w and 0 <= py < out_h:
            green = (0, 255, 0, 255)
            draw.line([(px - 25, py), (px - 5, py)], fill=green, width=2)
            draw.line([(px + 5, py), (px + 25, py)], fill=green, width=2)
            draw.line([(px, py - 25), (px, py - 5)], fill=green, width=2)
            draw.line([(px, py + 5), (px, py + 25)], fill=green, width=2)
            draw.ellipse([(px - 3, py - 3), (px + 3, py + 3)], outline=green, width=2)

            label = f"({mx_c},{my_c})"
            tx = px + 8 if px + 110 < out_w else max(2, px - 105)
            ty = py + 8 if py + 24 < out_h else max(2, py - 24)
            draw.text(
                (tx, ty),
                label,
                fill=green,
                font=font,
                stroke_width=2,
                stroke_fill=(0, 0, 0, 230),
            )

    return PILImage.alpha_composite(base, overlay)


def _resize_image(img: PILImage.Image, target_size: tuple[int, int]) -> PILImage.Image:
    """Resize image to exact target_size using the fastest sharp filter.

    Exact integer downscales (e.g. 4K 3840x2160 -> 1920x1080 or dual-4K -> 1920x540)
    use Pillow's SIMD box-averaging ``Image.reduce()`` (~3.5ms vs ~46ms LANCZOS),
    preserving crisp UI text with zero ringing. Non-integer ratios fall back to
    ``BICUBIC`` with ``reducing_gap=2.0`` (~18-31ms, visibly sharper than
    ``BILINEAR`` on small UI fonts).
    """
    if img.size == target_size:
        return img
    src_w, src_h = img.size
    target_w, target_h = target_size
    if (
        src_w >= target_w
        and src_h >= target_h
        and src_w % target_w == 0
        and src_h % target_h == 0
    ):
        fx = src_w // target_w
        fy = src_h // target_h
        if fx > 1 or fy > 1:
            return img.reduce((fx, fy))
    return img.resize(target_size, PILImage.Resampling.BICUBIC, reducing_gap=2.0)


def _encode_image(img: PILImage.Image, fmt: str, quality: int) -> bytes:
    rgb = img if img.mode == "RGB" else img.convert("RGB")
    buf = io.BytesIO()
    q = max(1, min(100, int(quality)))
    if fmt == "webp":
        rgb.save(buf, format="WEBP", quality=q, method=WEBP_METHOD)
    elif fmt == "jpeg":
        rgb.save(buf, format="JPEG", quality=q, optimize=False)
    elif fmt == "png":
        rgb.save(buf, format="PNG", optimize=False)
    else:  # pragma: no cover - guarded by _normalize_format
        raise ValueError(f"Unsupported format {fmt!r}")
    return buf.getvalue()


def _run_grim(cmd: list[str], env: dict[str, str]) -> PILImage.Image:
    try:
        proc = subprocess.run(
            cmd,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            env=env,
            timeout=15.0,
            close_fds=True,
        )
    except (OSError, subprocess.SubprocessError) as exc:
        raise RuntimeError(f"grim execution failed: {exc}") from exc

    if proc.returncode != 0:
        err = proc.stderr.decode("utf-8", errors="replace").strip()
        raise RuntimeError(f"grim exited with code {proc.returncode}: {err}")

    try:
        img = PILImage.open(io.BytesIO(proc.stdout))
        img.load()
        return img
    except Exception as exc:
        raise RuntimeError(f"Failed to decode grim image output: {exc}") from exc


def capture_screen(
    ipc: Any,
    coord_space: CoordSpace,
    *,
    monitor: str | None = None,
    fmt: str = "webp",
    quality: int = 82,
    include_cursor: bool = True,
    grid: int = 0,
    mark: tuple[int, int] | None = None,
) -> CaptureResult:
    """Capture the full desktop or a single monitor into canonical coordinates."""
    t0 = time.perf_counter()
    fmt_norm = _normalize_format(fmt)
    mime_type = _MIME_TYPES[fmt_norm]

    cmd = ["grim", "-t", "ppm"]
    if include_cursor:
        cmd.append("-c")

    if monitor is not None:
        mon = coord_space.monitor_by_name(monitor)
        cmd += ["-o", mon.name, "-"]
        mon_rect = coord_space.logical_rect_to_canonical(
            mon.x, mon.y, mon.logical_w, mon.logical_h
        )
        origin_x = mon_rect["x"]
        origin_y = mon_rect["y"]
        canon_w = max(1, mon_rect["width"])
        canon_h = max(1, mon_rect["height"])
        target_w, target_h = cap_dimensions(canon_w, canon_h, MAX_PIXELS)
    else:
        # Keep `-s 1` for mixed-scale multi-monitor layouts so grim composites
        # outputs into uniform logical coordinates. For uniform-scale desktops,
        # omit `-s` so grim captures natively (~34ms on 4K) instead of hitting
        # pixman's ~220ms software downscaler (`-s 0.5`), then downscale in Pillow.
        scales = {round(m.scale, 4) for m in coord_space.monitors}
        if len(scales) > 1:
            cmd += ["-s", "1"]
        cmd.append("-")
        origin_x = 0
        origin_y = 0
        canon_w = coord_space.width
        canon_h = coord_space.height
        target_w, target_h = cap_dimensions(coord_space.width, coord_space.height, MAX_PIXELS)

    img = _run_grim(cmd, ipc.session.env())
    img = _resize_image(img, (target_w, target_h))

    out_w, out_h = img.size
    scale_x = out_w / float(canon_w)
    scale_y = out_h / float(canon_h)

    img = _apply_overlays(
        img,
        origin_x=origin_x,
        origin_y=origin_y,
        scale_x=scale_x,
        scale_y=scale_y,
        grid=grid,
        mark=mark,
    )
    data = _encode_image(img, fmt_norm, quality)
    capture_ms = round((time.perf_counter() - t0) * 1000.0, 2)

    metadata: dict[str, Any] = {
        "width": out_w,
        "height": out_h,
        "format": fmt_norm,
        "mime_type": mime_type,
        "bytes": len(data),
        "capture_ms": capture_ms,
        "monitor": monitor,
        "origin_x": origin_x,
        "origin_y": origin_y,
        "scale_x": round(scale_x, 6),
        "scale_y": round(scale_y, 6),
        "coord_space": coord_space.to_dict(),
    }
    return CaptureResult(
        data=data,
        mime_type=mime_type,
        format=fmt_norm,
        width=out_w,
        height=out_h,
        metadata=metadata,
    )


def capture_zoom(
    ipc: Any,
    coord_space: CoordSpace,
    *,
    x: int,
    y: int,
    width: int,
    height: int,
    fmt: str = "webp",
    quality: int = 90,
    include_cursor: bool = True,
    grid: int = 0,
    mark: tuple[int, int] | None = None,
) -> CaptureResult:
    """Capture a native-resolution crop of a canonical coordinate region."""
    if width <= 0 or height <= 0:
        raise ValueError(f"Zoom region width and height must be positive, got {width}x{height}")

    t0 = time.perf_counter()
    fmt_norm = _normalize_format(fmt)
    mime_type = _MIME_TYPES[fmt_norm]

    x1 = max(0, min(coord_space.width - 1, int(x)))
    y1 = max(0, min(coord_space.height - 1, int(y)))
    x2 = max(x1 + 1, min(coord_space.width, int(x) + int(width)))
    y2 = max(y1 + 1, min(coord_space.height, int(y) + int(height)))

    lx1, ly1 = coord_space.canonical_to_logical(x1, y1)
    lx2, ly2 = coord_space.canonical_to_logical(x2, y2)

    gl_x = math.floor(lx1)
    gl_y = math.floor(ly1)
    gl_w = max(1, math.ceil(lx2) - gl_x)
    gl_h = max(1, math.ceil(ly2) - gl_y)
    geom = f"{gl_x},{gl_y} {gl_w}x{gl_h}"

    cmd = ["grim", "-t", "ppm"]
    if include_cursor:
        cmd.append("-c")
    cmd += ["-g", geom, "-"]

    img = _run_grim(cmd, ipc.session.env())
    capped_w, capped_h = cap_dimensions(img.width, img.height, MAX_PIXELS)
    img = _resize_image(img, (capped_w, capped_h))

    out_w, out_h = img.size

    actual_cx1, actual_cy1 = coord_space.logical_to_canonical(gl_x, gl_y)
    actual_cx2, actual_cy2 = coord_space.logical_to_canonical(gl_x + gl_w, gl_y + gl_h)
    span_w = max(1e-6, actual_cx2 - actual_cx1)
    span_h = max(1e-6, actual_cy2 - actual_cy1)

    origin_x: int | float = round(actual_cx1) if abs(actual_cx1 - round(actual_cx1)) < 1e-6 else round(actual_cx1, 3)
    origin_y: int | float = round(actual_cy1) if abs(actual_cy1 - round(actual_cy1)) < 1e-6 else round(actual_cy1, 3)
    region_w: int | float = round(span_w) if abs(span_w - round(span_w)) < 1e-6 else round(span_w, 3)
    region_h: int | float = round(span_h) if abs(span_h - round(span_h)) < 1e-6 else round(span_h, 3)

    scale_x = out_w / span_w
    scale_y = out_h / span_h

    img = _apply_overlays(
        img,
        origin_x=actual_cx1,
        origin_y=actual_cy1,
        scale_x=scale_x,
        scale_y=scale_y,
        grid=grid,
        mark=mark,
    )
    data = _encode_image(img, fmt_norm, quality)
    capture_ms = round((time.perf_counter() - t0) * 1000.0, 2)

    metadata: dict[str, Any] = {
        "width": out_w,
        "height": out_h,
        "format": fmt_norm,
        "mime_type": mime_type,
        "bytes": len(data),
        "capture_ms": capture_ms,
        "origin_x": origin_x,
        "origin_y": origin_y,
        "region_width": region_w,
        "region_height": region_h,
        "scale_x": round(scale_x, 6),
        "scale_y": round(scale_y, 6),
        "logical_geometry": geom,
    }
    return CaptureResult(
        data=data,
        mime_type=mime_type,
        format=fmt_norm,
        width=out_w,
        height=out_h,
        metadata=metadata,
    )
