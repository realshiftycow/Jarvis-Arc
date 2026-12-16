"""FastMCP server for Hyprland computer-use built on ``hypr_cua.server_core``."""

from __future__ import annotations

import json
from typing import Any, Optional

import anyio
from mcp.types import TextContent
from pydantic import Field

from hypr_cua.ipc import HyprlandIPC
from hypr_cua.schemas import DEFAULT_MAX_DIM
from hypr_cua.server_core import CuaServerApp, OptionalMaxDimParam

SERVER_INSTRUCTIONS = (
    "Hyprland CUA (canonical px): "
    "screenshot, zoom, act, get_state, list_windows, focus_window, hyprctl, clipboard. "
    "WM: hyprctl/focus_window (not hotkeys/bash). "
    "Batch in act(); chain WM+act/zoom in 1 script. "
    "image(content[0]), JSON=content[1].text."
)
assert len(SERVER_INSTRUCTIONS) <= 245

app = CuaServerApp(
    name="hyprland",
    instructions=SERVER_INSTRUCTIONS,
    compositor_label="Hyprland",
    ipc_factory=HyprlandIPC,
    window_id_fields=("address", "class"),
)

mcp = app.mcp
configure_runtime = app.configure_runtime
reset_runtime = app.reset_runtime
reset_clock = app.reset_clock


def _normalize_hyprctl_command(command: str) -> str:
    cmd = command.strip()
    if not cmd:
        raise ValueError("command must not be empty")
    lower = cmd.lower()
    if lower.startswith("j/"):
        return f"j/{cmd[2:]}"
    if lower.startswith(("dispatch ", "batch ", "keyword ", "[[batch]]")):
        return cmd
    if lower.endswith(" -j"):
        return f"j/{cmd[:-3].strip()}"
    if lower.startswith("-j "):
        return f"j/{cmd[3:].strip()}"
    return cmd


def _focus_window_sync(selector: str, resolved_max_dim: int) -> list[TextContent]:
    response = app.get_ipc().dispatch("focuswindow", selector).strip()
    return app.focus_result(
        selector=selector,
        ok=response.lower() == "ok",
        response=response,
        resolved_max_dim=resolved_max_dim,
    )


@mcp.tool(structured_output=False)
async def focus_window(
    address: str = Field(
        default="",
        description="Window address from list_windows(), e.g. '0x55a1b2c3d4e0' (provide exactly one selector; default '').",
    ),
    class_regex: str = Field(
        default="",
        description="Regex matching Hyprland window class, e.g. '^kitty$' or 'zen' (provide exactly one selector; default '').",
    ),
    title_regex: str = Field(
        default="",
        description="Regex matching window title (provide exactly one selector; default '').",
    ),
    pid: Optional[int] = Field(
        default=None,
        ge=1,
        description="Process ID of target window (>= 1; provide exactly one selector; default null).",
    ),
    max_dim: OptionalMaxDimParam = None,
) -> list[TextContent]:
    """Automatically switch to a Hyprland window's workspace and focus it via native `focuswindow`.

    Switches to the target window's workspace and focuses it in one call (no workspace hotkeys needed).
    Synchronous: immediately chain with act() or screenshot() in the same script (no extra turn needed).
    Provide exactly one of address, class_regex, title_regex, or pid.
    Returns JSON at content[0].text: {ok, selector, response, active_window, timestamp, ms_since_prev_call, ms_since_last_action}.
    """
    selectors: list[str] = []
    if address:
        selectors.append(f"address:{address}")
    if pid is not None:
        selectors.append(f"pid:{pid}")
    if class_regex:
        selectors.append(f"class:{class_regex}")
    if title_regex:
        selectors.append(f"title:{title_regex}")

    if len(selectors) != 1:
        raise ValueError(
            "Provide exactly one selector: address, class_regex, title_regex, or pid"
        )

    resolved_max_dim = DEFAULT_MAX_DIM if max_dim is None else max_dim
    return await anyio.to_thread.run_sync(_focus_window_sync, selectors[0], resolved_max_dim)


def _hyprctl_sync(sent: str) -> list[TextContent]:
    sent_lower = sent.lower()
    ipc = app.get_ipc()
    raw_output = ipc.raw(sent)
    if sent_lower == "dispatch" or sent_lower.startswith("dispatch "):
        ok = raw_output.strip().lower() == "ok"
        output: Any = raw_output
        if ok:
            app.record_action()
    elif sent_lower.startswith("j/"):
        ok = True
        try:
            output = json.loads(raw_output)
        except json.JSONDecodeError:
            output = raw_output
    else:
        ok = True
        output = raw_output
    return [app.json_block({"ok": ok, "command": sent, "output": output})]


@mcp.tool(structured_output=False)
async def hyprctl(
    command: str = Field(
        ...,
        min_length=1,
        description="Raw Hyprland IPC command/dispatcher: e.g. 'dispatch workspace 2', 'dispatch exec kitty', 'dispatch killactive', 'j/binds', 'j/clients', 'j/monitors', 'workspaces -j'.",
    ),
) -> list[TextContent]:
    """Send a Hyprland IPC command/dispatcher directly over `.socket.sock` (no shell/env needed).

    Use for workspace switching (`dispatch workspace 2`), launch commands (`dispatch exec <cmd>`),
    closing windows (`dispatch killactive`), or JSON queries (`j/binds`, `j/clients`, `j/monitors`,
    `j/workspaces`, `j/activeworkspace`, or `... -j`).
    Synchronous: immediately chain with act() or screenshot() in the same script (no extra turn needed).
    Returns JSON at content[0].text: {ok, command, output} plus timing fields (`timestamp`,
    `ms_since_prev_call`, `ms_since_last_action`); `ok` is false if a `dispatch` command
    fails (`dispatch` updates `ms_since_last_action` on ok; `j/` queries auto-parse JSON into `output`).
    """
    sent = _normalize_hyprctl_command(command)
    return await anyio.to_thread.run_sync(_hyprctl_sync, sent)


if __name__ == "__main__":
    mcp.run()
