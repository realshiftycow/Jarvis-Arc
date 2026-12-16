"""FastMCP server for Sway (wlroots) computer-use built on ``hypr_cua.server_core``."""

from __future__ import annotations

from typing import Any, Optional

import anyio
from mcp.types import TextContent
from pydantic import Field

from hypr_cua.schemas import DEFAULT_MAX_DIM
from hypr_cua.server_core import CuaServerApp, OptionalMaxDimParam
from hypr_cua.sway_ipc import (
    IPC_RUN_COMMAND,
    IPC_SEND_TICK,
    IPC_SYNC,
    SwayIPC,
    parse_swaymsg_command,
)

SERVER_INSTRUCTIONS = (
    "Sway CUA (canonical px): "
    "screenshot, zoom, act, get_state, list_windows, focus_window, swaymsg, clipboard. "
    "WM: swaymsg/focus_window (not hotkeys/bash). "
    "Batch in act(); chain WM+act/zoom in 1 script. "
    "image(content[0]), JSON=content[1].text."
)
assert len(SERVER_INSTRUCTIONS) <= 245

app = CuaServerApp(
    name="sway",
    instructions=SERVER_INSTRUCTIONS,
    compositor_label="Sway",
    ipc_factory=SwayIPC,
    window_id_fields=("con_id", "app_id", "class"),
    cursor_doc="cursor=null (Sway IPC does not expose pointer coords)",
)

mcp = app.mcp
configure_runtime = app.configure_runtime
reset_runtime = app.reset_runtime
reset_clock = app.reset_clock


def _escape_criteria_regex(value: str) -> str:
    """Safely embed a PCRE regex inside a Sway double-quoted criteria value."""
    if any(ch in value for ch in ("\r", "\n", "\x00")):
        raise ValueError("Selector regex must not contain control characters (CR/LF/NUL)")
    # Sway's criteria parser strips \" to " inside "..." while leaving other \x
    # sequences intact for PCRE. Escape any unescaped double-quotes, and reject
    # a trailing backslash which would escape the closing quote.
    out: list[str] = []
    backslashes = 0
    for ch in value:
        if ch == "\\":
            backslashes += 1
            out.append(ch)
        elif ch == '"':
            if backslashes % 2 == 0:
                out.append('\\"')
            else:
                out.append('"')
            backslashes = 0
        else:
            backslashes = 0
            out.append(ch)
    if backslashes > 0:
        raise ValueError("Selector regex must not end with a trailing backslash")
    return "".join(out)


def _command_ok(msg_type: int, output: Any) -> bool:
    if msg_type == IPC_RUN_COMMAND:
        return isinstance(output, list) and len(output) > 0 and all(
            isinstance(item, dict) and bool(item.get("success", False)) for item in output
        )
    if msg_type in (IPC_SEND_TICK, IPC_SYNC):
        return isinstance(output, dict) and bool(output.get("success", False))
    return True


def _run_command_mutated(output: Any) -> bool:
    return isinstance(output, list) and any(
        isinstance(item, dict) and bool(item.get("success", False)) for item in output
    )


def _focus_window_sync(selector: str, resolved_max_dim: int) -> list[TextContent]:
    response = app.get_ipc().run_command(f"{selector} focus")
    return app.focus_result(
        selector=selector,
        ok=_command_ok(IPC_RUN_COMMAND, response),
        response=response,
        resolved_max_dim=resolved_max_dim,
    )


@mcp.tool(structured_output=False)
async def focus_window(
    con_id: Optional[int] = Field(
        default=None,
        ge=1,
        description="Sway container ID from list_windows(), e.g. 9 (provide exactly one selector; default null).",
    ),
    app_id_regex: str = Field(
        default="",
        description="Regex matching Wayland app_id, e.g. '^foot$' or 'firefox' (provide exactly one selector; default '').",
    ),
    class_regex: str = Field(
        default="",
        description="Regex matching XWayland window class, e.g. 'XTerm' (provide exactly one selector; default '').",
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
    """Automatically switch to a Sway window's workspace and focus it via native criteria `focus`.

    Switches to the target window's workspace (or unhides from scratchpad) and focuses it in one call.
    Synchronous: immediately chain with act() or screenshot() in the same script (no extra turn needed).
    Note: regex selectors focus every matching window in turn (prefer `con_id` from list_windows() when
    multiple windows match). Provide exactly one of con_id, app_id_regex, class_regex, title_regex, or pid.
    Returns JSON at content[0].text: {ok, selector, response, active_window, timestamp, ms_since_prev_call, ms_since_last_action}.
    """
    selectors: list[str] = []
    if con_id is not None:
        selectors.append(f"[con_id={con_id}]")
    if pid is not None:
        selectors.append(f"[pid={pid}]")
    if app_id_regex:
        selectors.append(f'[app_id="{_escape_criteria_regex(app_id_regex)}"]')
    if class_regex:
        selectors.append(f'[class="{_escape_criteria_regex(class_regex)}"]')
    if title_regex:
        selectors.append(f'[title="{_escape_criteria_regex(title_regex)}"]')

    if len(selectors) != 1:
        raise ValueError(
            "Provide exactly one selector: con_id, app_id_regex, class_regex, title_regex, or pid"
        )

    resolved_max_dim = DEFAULT_MAX_DIM if max_dim is None else max_dim
    return await anyio.to_thread.run_sync(_focus_window_sync, selectors[0], resolved_max_dim)


def _swaymsg_sync(type_name: str, msg_type: int, payload: str) -> list[TextContent]:
    ipc = app.get_ipc()
    output = ipc.raw_ipc(msg_type, payload)
    ok = _command_ok(msg_type, output)
    if msg_type == IPC_RUN_COMMAND and _run_command_mutated(output):
        app.record_action()
    sent = payload if msg_type == IPC_RUN_COMMAND else (f"{type_name} {payload}".strip())
    return [
        app.json_block(
            {
                "ok": ok,
                "msg_type": type_name,
                "command": sent,
                "output": output,
            }
        )
    ]


@mcp.tool(structured_output=False)
async def swaymsg(
    command: str = Field(
        ...,
        min_length=1,
        description=(
            "Sway IPC command or query: e.g. 'workspace number 2', 'exec foot', 'kill', "
            "'[con_id=9] focus', 'get_tree', 'get_workspaces', 'get_outputs', 'get_inputs', "
            "'get_seats', or '-t get_workspaces'."
        ),
    ),
) -> list[TextContent]:
    """Send a Sway IPC command or query directly over `$SWAYSOCK` (no shell/env needed).

    Use for workspace switching (`workspace number 2`), launching apps (`exec <cmd>`),
    closing windows (`kill`), or JSON queries (`get_tree`, `get_workspaces`, `get_outputs`,
    `get_inputs`, `get_seats`, `get_marks`, `get_version`, `get_config`, or `-t <type>`).
    Synchronous: immediately chain with act() or screenshot() in the same script (no extra turn needed).
    Returns JSON at content[0].text: {ok, msg_type, command, output} plus timing fields (`timestamp`,
    `ms_since_prev_call`, `ms_since_last_action`); `ok` is false if any subcommand fails
    (`run_command` updates `ms_since_last_action` whenever any subcommand succeeds; `get_*` queries return parsed JSON).
    """
    type_name, msg_type, payload = parse_swaymsg_command(command)
    return await anyio.to_thread.run_sync(_swaymsg_sync, type_name, msg_type, payload)


if __name__ == "__main__":
    mcp.run()
