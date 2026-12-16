"""Unit and real headless-Sway integration tests for sway_ipc and sway_server."""

from __future__ import annotations

import asyncio
import base64
import io
import json
import os
import queue
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path
from typing import Any
from unittest.mock import MagicMock, patch

import pytest
from mcp.types import ImageContent, TextContent
from PIL import Image as PILImage

from hypr_cua import server_core, sway_server
from hypr_cua.coords import CoordSpace
from hypr_cua.input_client import InputClient, InputError
from hypr_cua.sway_ipc import (
    IPC_GET_BAR_CONFIG,
    IPC_GET_OUTPUTS,
    IPC_GET_SEATS,
    IPC_GET_TREE,
    IPC_GET_WORKSPACES,
    IPC_RUN_COMMAND,
    IPC_SEND_TICK,
    IPC_SYNC,
    SwayIPC,
    SwayIPCError,
    SwaySession,
    _IPC_HEADER,
    _IPC_MAGIC,
    parse_swaymsg_command,
)

ROOT = Path(__file__).resolve().parent.parent
RUN_SWAY_MCP = ROOT / "run-sway-mcp.sh"
HYPR_INPUT_BIN = ROOT / "native" / "hypr-input"

CORE_SWAY_TOOLS = {
    "screenshot",
    "zoom",
    "act",
    "get_state",
    "list_windows",
    "focus_window",
    "swaymsg",
    "clipboard",
}

EXPECTED_SWAY_TOOLS = CORE_SWAY_TOOLS | {
    "click",
    "drag",
    "scroll",
    "type_text",
    "keypress",
    "wait",
}


# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------


def _recv_exact(conn: socket.socket, n: int) -> bytes:
    buf = b""
    while len(buf) < n:
        chunk = conn.recv(n - len(buf))
        if not chunk:
            break
        buf += chunk
    return buf


def _start_mock_sway_socket(
    sock_path: Path,
    handler: Any,
) -> tuple[socket.socket, threading.Thread, threading.Event]:
    if sock_path.exists():
        sock_path.unlink()
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(str(sock_path))
    srv.listen(16)
    srv.settimeout(0.1)
    stop = threading.Event()

    def _serve() -> None:
        while not stop.is_set():
            try:
                conn, _ = srv.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            with conn:
                hdr = _recv_exact(conn, _IPC_HEADER.size)
                if len(hdr) < _IPC_HEADER.size:
                    continue
                magic, length, mtype = _IPC_HEADER.unpack(hdr)
                assert magic == _IPC_MAGIC
                payload = _recv_exact(conn, length).decode("utf-8") if length else ""
                reply_obj = handler(mtype, payload)
                reply_bytes = json.dumps(reply_obj).encode("utf-8")
                conn.sendall(_IPC_HEADER.pack(_IPC_MAGIC, len(reply_bytes), mtype) + reply_bytes)

    thread = threading.Thread(target=_serve, daemon=True)
    thread.start()
    return srv, thread, stop


def _stop_mock_socket(srv: socket.socket, thread: threading.Thread, stop: threading.Event) -> None:
    stop.set()
    try:
        srv.close()
    except OSError:
        pass
    thread.join(timeout=2.0)


def _walk_schema(node: Any, path: str = "$"):
    if isinstance(node, dict):
        yield path, node
        for k, v in node.items():
            yield from _walk_schema(v, f"{path}.{k}")
    elif isinstance(node, list):
        for i, item in enumerate(node):
            yield from _walk_schema(item, f"{path}[{i}]")


# ---------------------------------------------------------------------------
# 1. parse_swaymsg_command tests
# ---------------------------------------------------------------------------


@pytest.mark.parametrize(
    ("raw", "expected"),
    [
        ("get_tree", ("get_tree", IPC_GET_TREE, "")),
        ("get_workspaces", ("get_workspaces", IPC_GET_WORKSPACES, "")),
        ("get_outputs", ("get_outputs", IPC_GET_OUTPUTS, "")),
        ("GET_SEATS", ("get_seats", IPC_GET_SEATS, "")),
        ("get_bar_config bar-0", ("get_bar_config", IPC_GET_BAR_CONFIG, "bar-0")),
        ("-t get_tree", ("get_tree", IPC_GET_TREE, "")),
        ("-r -t get_outputs", ("get_outputs", IPC_GET_OUTPUTS, "")),
        ("--raw --type=get_seats", ("get_seats", IPC_GET_SEATS, "")),
        ("-p -t get_bar_config bar-1", ("get_bar_config", IPC_GET_BAR_CONFIG, "bar-1")),
        ("workspace number 2", ("run_command", IPC_RUN_COMMAND, "workspace number 2")),
        ("-- workspace number 2", ("run_command", IPC_RUN_COMMAND, "workspace number 2")),
        ("-t run_command exec foot", ("run_command", IPC_RUN_COMMAND, "exec foot")),
        ("run_command kill", ("run_command", IPC_RUN_COMMAND, "kill")),
        ('[con_id=9] focus', ("run_command", IPC_RUN_COMMAND, '[con_id=9] focus')),
        ("send_tick ping", ("send_tick", IPC_SEND_TICK, "ping")),
        ("-t send_tick hello world", ("send_tick", IPC_SEND_TICK, "hello world")),
        ("swaymsg get_workspaces", ("get_workspaces", IPC_GET_WORKSPACES, "")),
        ("swaymsg workspace number 3", ("run_command", IPC_RUN_COMMAND, "workspace number 3")),
    ],
)
def test_parse_swaymsg_command_valid(raw: str, expected: tuple[str, int, str]) -> None:
    assert parse_swaymsg_command(raw) == expected


@pytest.mark.parametrize(
    "bad",
    [
        "",
        "   ",
        "--",
        "-t",
        "--type=",
        "-t subscribe",
        "subscribe ['window']",
        "-t unknown_type",
        "-t run_command",
        "run_command   ",
        "swaymsg",
        "swaymsg   ",
    ],
)
def test_parse_swaymsg_command_rejects_invalid(bad: str) -> None:
    with pytest.raises(ValueError):
        parse_swaymsg_command(bad)


# ---------------------------------------------------------------------------
# 2. SwaySession discovery & SwayIPC socket tests
# ---------------------------------------------------------------------------


def test_sway_session_discover_explicit_env_skips_probe(tmp_path: Path) -> None:
    env = {
        "XDG_RUNTIME_DIR": str(tmp_path),
        "SWAYSOCK": str(tmp_path / "sway-ipc.1000.42.sock"),
        "WAYLAND_DISPLAY": "wayland-7",
    }
    with patch("hypr_cua.sway_ipc._query_systemd_user_env") as mock_sd:
        sess = SwaySession.discover(env)
        mock_sd.assert_not_called()
    assert sess.swaysock == str(tmp_path / "sway-ipc.1000.42.sock")
    assert sess.wayland_display == "wayland-7"
    assert sess.auto_discovered is False


def test_sway_session_discover_skips_stale_and_non_display_sockets(tmp_path: Path) -> None:
    # Create a stale (non-listening) newer sway socket, a dead wayland-0 file,
    # and a LIVE non-display socket like swww's daemon socket (must be ignored).
    stale_sway = tmp_path / f"sway-ipc.{os.getuid()}.999999.sock"
    stale_sway.touch()
    stale_wl = tmp_path / "wayland-0"
    stale_wl.touch()
    (tmp_path / "wayland-1.lock").touch()

    live_sway = tmp_path / f"sway-ipc.{os.getuid()}.{os.getpid()}.sock"
    live_wl = tmp_path / "wayland-1"
    swww_sock = tmp_path / "wayland-1-swww-daemon..sock"

    srv_sway, th_sway, st_sway = _start_mock_sway_socket(live_sway, lambda _t, _p: {})
    srv_wl, th_wl, st_wl = _start_mock_sway_socket(live_wl, lambda _t, _p: {})
    srv_swww, th_swww, st_swww = _start_mock_sway_socket(swww_sock, lambda _t, _p: {})
    try:
        # Make stale and swww sockets strictly newer to prove filter + liveness probe win.
        future = time.time() + 60.0
        os.utime(stale_sway, (future, future))
        os.utime(stale_wl, (future, future))
        os.utime(swww_sock, (future + 10.0, future + 10.0))

        with patch("hypr_cua.sway_ipc._query_systemd_user_env", return_value={}):
            sess = SwaySession.discover({"XDG_RUNTIME_DIR": str(tmp_path)})

        assert sess.swaysock == str(live_sway)
        assert sess.wayland_display == "wayland-1"
        assert sess.auto_discovered is True
    finally:
        _stop_mock_socket(srv_sway, th_sway, st_sway)
        _stop_mock_socket(srv_wl, th_wl, st_wl)
        _stop_mock_socket(srv_swww, th_swww, st_swww)


def test_sway_session_discover_raises_without_live_wayland_display(tmp_path: Path) -> None:
    live_sway = tmp_path / f"sway-ipc.{os.getuid()}.{os.getpid()}.sock"
    swww_sock = tmp_path / "wayland-1-swww-daemon..sock"
    srv_sway, th_sway, st_sway = _start_mock_sway_socket(live_sway, lambda _t, _p: {})
    srv_swww, th_swww, st_swww = _start_mock_sway_socket(swww_sock, lambda _t, _p: {})
    try:
        with patch("hypr_cua.sway_ipc._query_systemd_user_env", return_value={}):
            with pytest.raises(SwayIPCError, match="WAYLAND_DISPLAY"):
                SwaySession.discover({"XDG_RUNTIME_DIR": str(tmp_path)})
    finally:
        _stop_mock_socket(srv_sway, th_sway, st_sway)
        _stop_mock_socket(srv_swww, th_swww, st_swww)


def test_sway_session_env_guarantees_utf8_locale(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setenv("LANG", "C")
    monkeypatch.setenv("LC_CTYPE", "POSIX")
    monkeypatch.setenv("LC_ALL", "C")
    sess = SwaySession("/run/user/1000", "/run/user/1000/sway-ipc.1000.1.sock", "wayland-1")
    env = sess.env()
    assert env["SWAYSOCK"] == "/run/user/1000/sway-ipc.1000.1.sock"
    assert env["WAYLAND_DISPLAY"] == "wayland-1"
    assert "utf-8" in env["LANG"].lower()
    assert "utf-8" in env["LC_CTYPE"].lower()
    assert "utf-8" in env["LC_ALL"].lower()


def test_sway_ipc_normalization_and_large_tree(tmp_path: Path) -> None:
    sock_path = tmp_path / f"sway-ipc.{os.getuid()}.{os.getpid()}.sock"

    big_nodes = [
        {
            "id": 100 + i,
            "type": "con",
            "app_id": "foot",
            "name": f"term-{i}-" + ("x" * 400),
            "pid": 5000 + i,
            "focused": i == 0,
            "floating": "auto_off",
            "fullscreen_mode": 0,
            "rect": {"x": i, "y": 0, "width": 500, "height": 400},
            "nodes": [],
            "floating_nodes": [],
        }
        for i in range(250)
    ]

    x11_win = {
        "id": 900,
        "type": "floating_con",
        "app_id": None,
        "window": 4194305,
        "window_properties": {"class": "XTerm", "instance": "xterm"},
        "name": "XTerm",
        "pid": 8888,
        "focused": False,
        "floating": "user_on",
        "fullscreen_mode": 0,
        "rect": {"x": 200, "y": 150, "width": 800, "height": 600},
        "nodes": [],
        "floating_nodes": [],
    }

    tree = {
        "id": 1,
        "type": "root",
        "nodes": [
            {
                "id": 2,
                "type": "output",
                "name": "HEADLESS-1",
                "nodes": [
                    {
                        "id": 3,
                        "type": "workspace",
                        "num": 1,
                        "name": "1",
                        "nodes": [
                            {
                                # Split container (must NOT be emitted as a window)
                                "id": 10,
                                "type": "con",
                                "name": None,
                                "nodes": big_nodes,
                                "floating_nodes": [],
                            }
                        ],
                        "floating_nodes": [x11_win],
                    }
                ],
                "floating_nodes": [],
            }
        ],
        "floating_nodes": [],
    }

    outputs = [
        {
            "name": "HEADLESS-1",
            "active": True,
            "focused": True,
            "scale": 1.5,
            "transform": "90",
            "current_mode": {"width": 1620, "height": 2880, "refresh": 60000},
            "rect": {"x": 0, "y": 0, "width": 1920, "height": 1080},
            "current_workspace": "1",
        },
        {
            "name": "DP-2",
            "active": False,
            "focused": False,
            "scale": 1.0,
            "transform": "normal",
            "current_mode": {"width": 1920, "height": 1080, "refresh": 60000},
            "rect": {"x": 1920, "y": 0, "width": 1920, "height": 1080},
            "current_workspace": None,
        },
    ]

    workspaces = [
        {"id": 3, "num": 1, "name": "1", "output": "HEADLESS-1", "focused": True, "visible": True}
    ]

    def _handler(mtype: int, payload: str) -> Any:
        if mtype == IPC_GET_OUTPUTS:
            return outputs
        if mtype == IPC_GET_WORKSPACES:
            return workspaces
        if mtype == IPC_GET_TREE:
            return tree
        if mtype == IPC_RUN_COMMAND:
            return [{"success": True}]
        return {}

    srv, th, stop = _start_mock_sway_socket(sock_path, _handler)
    try:
        ipc = SwayIPC(SwaySession(str(tmp_path), str(sock_path), "wayland-1"))
        mons = ipc.monitors()
        assert len(mons) == 2
        assert mons[0]["disabled"] is False
        assert mons[0]["transform"] == 1
        assert mons[0]["logical_width"] == 1920.0
        assert mons[0]["logical_height"] == 1080.0
        assert mons[0]["activeWorkspace"] == {"id": 1, "name": "1"}
        assert mons[1]["disabled"] is True

        cs = CoordSpace.from_monitors(mons, max_dim=1920)
        assert cs.width == 1920
        assert cs.height == 1080

        clients = ipc.clients()
        assert len(clients) == 251  # 250 tiled + 1 XWayland floating; split container excluded
        assert clients[0]["con_id"] == 100
        assert clients[0]["app_id"] == "foot"
        assert clients[0]["class"] is None
        assert clients[0]["focused"] is True
        assert clients[0]["floating"] is False

        xwin = next(c for c in clients if c["con_id"] == 900)
        assert xwin["app_id"] is None
        assert xwin["class"] == "XTerm"
        assert xwin["floating"] is True

        aw = ipc.active_window()
        assert aw["con_id"] == 100

        ws = ipc.active_workspace()
        assert ws["id"] == 1
        assert ws["name"] == "1"
        assert ws["monitor"] == "HEADLESS-1"
        assert ws["windows"] == 251

        assert ipc.cursor_pos() is None
    finally:
        _stop_mock_socket(srv, th, stop)


def test_sway_ipc_auto_recovers_after_compositor_restart(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    sock1 = tmp_path / f"sway-ipc.{os.getuid()}.101.sock"
    sock2 = tmp_path / f"sway-ipc.{os.getuid()}.202.sock"
    wl1 = tmp_path / "wayland-1"

    srv_wl, th_wl, st_wl = _start_mock_sway_socket(wl1, lambda _t, _p: {})
    srv1, th1, st1 = _start_mock_sway_socket(sock1, lambda _t, _p: [{"name": "OLD"}])
    srv2 = th2 = st2 = None
    try:
        monkeypatch.setenv("XDG_RUNTIME_DIR", str(tmp_path))
        monkeypatch.delenv("SWAYSOCK", raising=False)
        monkeypatch.delenv("I3SOCK", raising=False)
        monkeypatch.delenv("WAYLAND_DISPLAY", raising=False)

        with patch("hypr_cua.sway_ipc._query_systemd_user_env", return_value={}):
            ipc = SwayIPC()
            assert ipc.outputs_raw() == [{"name": "OLD"}]

            # Simulate sway restarting on a new socket path.
            _stop_mock_socket(srv1, th1, st1)
            sock1.unlink(missing_ok=True)
            srv2, th2, st2 = _start_mock_sway_socket(sock2, lambda _t, _p: [{"name": "NEW"}])

            assert ipc.outputs_raw() == [{"name": "NEW"}]
            assert ipc.session.swaysock == str(sock2)
    finally:
        _stop_mock_socket(srv1, th1, st1)
        if srv2 is not None and th2 is not None and st2 is not None:
            _stop_mock_socket(srv2, th2, st2)
        _stop_mock_socket(srv_wl, th_wl, st_wl)


def test_input_client_restarts_once_on_fatal_wayland_display_error(tmp_path: Path) -> None:
    """Fatal 'ERR wayland display error' triggers one fresh respawn at op start, not mid-op."""
    import stat as stat_mod
    import textwrap

    state_file = tmp_path / "daemon_state.txt"
    daemon = tmp_path / "mock-hypr-input"
    daemon.write_text(
        textwrap.dedent(
            f"""\
            #!{sys.executable}
            import sys
            from pathlib import Path
            state = Path({str(state_file)!r})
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
                if not state.exists() and cmd.startswith("KEY_TAP"):
                    state.write_text("died-once", encoding="utf-8")
                    sys.stdout.write("ERR wayland display error\\n")
                    sys.stdout.flush()
                    sys.exit(1)
                if state.exists() and state.read_text() == "fail-mid-op" and cmd.startswith("CLICK"):
                    sys.stdout.write("ERR wayland display error\\n")
                    sys.stdout.flush()
                    sys.exit(1)
                sys.stdout.write("OK\\n")
                sys.stdout.flush()
            """
        ),
        encoding="utf-8",
    )
    daemon.chmod(daemon.stat().st_mode | stat_mod.S_IEXEC)

    ipc = MagicMock()
    ipc.session.env.return_value = dict(os.environ)
    client = InputClient(ipc, binary_path=daemon, post_ready_settle=0.0)
    try:
        # First op hits fatal wayland display error -> automatically respawns & succeeds!
        client.keypress(["Return"])
        assert state_file.read_text() == "died-once"

        # Mid-op failure (after MOVE already dispatched) must NOT silently respawn and replay CLICK.
        state_file.write_text("fail-mid-op", encoding="utf-8")
        cs = CoordSpace.from_monitors(
            [{"name": "HEADLESS-1", "x": 0, "y": 0, "width": 1920, "height": 1080, "scale": 1.0}]
        )
        with pytest.raises(InputError, match="wayland display error"):
            client.click(100, 100, cs)
    finally:
        client.close()


def test_input_client_detects_sway_app_id_and_xwayland_terminal() -> None:
    ipc = MagicMock()
    client = InputClient(ipc)

    ipc.active_window.return_value = {"con_id": 9, "app_id": "foot", "class": None}
    assert client._detect_paste_keys(None) == ["ctrl", "shift", "v"]

    ipc.active_window.return_value = {"con_id": 10, "app_id": None, "class": "XTerm"}
    assert client._detect_paste_keys(None) == ["ctrl", "shift", "v"]

    ipc.active_window.return_value = {"con_id": 11, "app_id": "firefox", "class": None}
    assert client._detect_paste_keys(None) == ["ctrl", "v"]


# ---------------------------------------------------------------------------
# 3. sway_server MCP surface, schemas, focus_window, swaymsg & timing tests
# ---------------------------------------------------------------------------


def test_sway_instructions_and_schema_hygiene() -> None:
    inst = sway_server.mcp.instructions
    assert inst is not None
    assert len(inst) <= 245
    for tool_name in CORE_SWAY_TOOLS:
        assert tool_name in inst
    assert "swaymsg/focus_window" in inst
    assert "image(content[0])" in inst
    assert "content[1].text" in inst

    tools = asyncio.run(sway_server.mcp.list_tools())
    assert {t.name for t in tools} == EXPECTED_SWAY_TOOLS
    for tool in tools:
        assert tool.outputSchema is None
        assert tool.description and len(tool.description.strip()) > 10
        schema = tool.inputSchema
        for path, obj in _walk_schema(schema):
            assert "oneOf" not in obj, f"Forbidden oneOf in {tool.name} at {path}"
            assert "discriminator" not in obj, f"Avoid discriminator in {tool.name} at {path}"
        for prop_name, prop_schema in schema.get("properties", {}).items():
            desc = prop_schema.get("description", "")
            assert desc and len(desc) >= 15, f"{tool.name}.{prop_name} missing rich description"


def test_sway_server_tools_focus_swaymsg_and_timing() -> None:
    ipc = MagicMock()
    ipc.monitors.return_value = [
        {
            "name": "HEADLESS-1",
            "x": 0.0,
            "y": 0.0,
            "width": 1920,
            "height": 1080,
            "logical_width": 1920.0,
            "logical_height": 1080.0,
            "scale": 1.0,
            "transform": 0,
            "focused": True,
            "disabled": False,
            "activeWorkspace": {"id": 1, "name": "1"},
        }
    ]
    win_foot = {
        "con_id": 9,
        "app_id": "foot",
        "class": None,
        "title": "shell",
        "workspace": {"id": 1, "name": "1"},
        "pid": 1234,
        "focused": True,
        "floating": False,
        "fullscreen": False,
        "at": [15.0, 15.0],
        "size": [1890.0, 1050.0],
    }
    win_x11 = {
        "con_id": 12,
        "app_id": None,
        "class": "XTerm",
        "title": "XTerm",
        "workspace": {"id": 2, "name": "2"},
        "pid": 5678,
        "focused": False,
        "floating": True,
        "fullscreen": False,
        "at": [100.0, 100.0],
        "size": [800.0, 600.0],
    }
    ipc.clients.return_value = [win_foot, win_x11]
    ipc.active_window.return_value = win_foot
    ipc.active_workspace.return_value = {"id": 1, "name": "1", "monitor": "HEADLESS-1", "windows": 1}
    ipc.cursor_pos.return_value = None

    def _raw_ipc(mtype: int, payload: str = "") -> Any:
        if mtype == IPC_GET_WORKSPACES:
            return [{"num": 1, "name": "1", "focused": True}]
        if mtype == IPC_SYNC:
            return {"success": False}
        if mtype == IPC_SEND_TICK:
            return {"success": True}
        if mtype == IPC_RUN_COMMAND:
            if ";" in payload and "bogus" in payload:
                return [{"success": True}, {"success": False, "error": "Unknown command"}]
            if "bogus" in payload or "missing" in payload:
                return [{"success": False, "error": "No matching node."}]
            return [{"success": True}]
        return {}

    ipc.raw_ipc.side_effect = _raw_ipc
    ipc.run_command.side_effect = lambda cmd: _raw_ipc(IPC_RUN_COMMAND, cmd)

    sway_server.reset_runtime()
    sway_server.configure_runtime(ipc=ipc)
    try:
        # 1) Read-only get_state & list_windows do not advance ms_since_last_action
        st = json.loads(asyncio.run(sway_server.mcp.call_tool("get_state", {}))[0].text)
        assert st["cursor"] is None
        assert st["active_window"]["con_id"] == 9
        assert st["active_window"]["app_id"] == "foot"
        assert st["active_window"]["class"] is None
        assert st["ms_since_last_action"] is None

        lw = json.loads(asyncio.run(sway_server.mcp.call_tool("list_windows", {}))[0].text)
        assert len(lw["windows"]) == 2
        assert lw["windows"][1]["con_id"] == 12
        assert lw["windows"][1]["class"] == "XTerm"
        assert lw["windows"][1]["floating"] is True
        assert lw["ms_since_last_action"] is None

        # 2) Read-only swaymsg query, sync, and send_tick do not advance ms_since_last_action
        q = json.loads(asyncio.run(sway_server.mcp.call_tool("swaymsg", {"command": "get_workspaces"}))[0].text)
        assert q["ok"] is True
        assert q["msg_type"] == "get_workspaces"
        assert q["output"] == [{"num": 1, "name": "1", "focused": True}]
        assert q["ms_since_last_action"] is None

        sync_res = json.loads(asyncio.run(sway_server.mcp.call_tool("swaymsg", {"command": "sync"}))[0].text)
        assert sync_res["ok"] is False
        assert sync_res["ms_since_last_action"] is None

        tick_res = json.loads(
            asyncio.run(sway_server.mcp.call_tool("swaymsg", {"command": "send_tick hi"}))[0].text
        )
        assert tick_res["ok"] is True
        assert tick_res["ms_since_last_action"] is None

        # 3) Failed mutating swaymsg leaves ms_since_last_action null
        bad = json.loads(asyncio.run(sway_server.mcp.call_tool("swaymsg", {"command": "bogus"}))[0].text)
        assert bad["ok"] is False
        assert bad["ms_since_last_action"] is None

        # 3b) Partially succeeding chained run_command reports ok=False AND records action
        partial = json.loads(
            asyncio.run(
                sway_server.mcp.call_tool("swaymsg", {"command": "workspace number 4; bogus"})
            )[0].text
        )
        assert partial["ok"] is False
        assert isinstance(partial["ms_since_last_action"], int)

        # 4) Successful mutating swaymsg advances ms_since_last_action
        ok_cmd = json.loads(
            asyncio.run(sway_server.mcp.call_tool("swaymsg", {"command": "workspace number 2"}))[0].text
        )
        assert ok_cmd["ok"] is True
        assert ok_cmd["msg_type"] == "run_command"
        assert isinstance(ok_cmd["ms_since_last_action"], int)

        # 5) focus_window selectors & validation
        fw = json.loads(asyncio.run(sway_server.mcp.call_tool("focus_window", {"con_id": 9}))[0].text)
        assert fw["ok"] is True
        assert fw["selector"] == "[con_id=9]"

        fw_q = json.loads(
            asyncio.run(
                sway_server.mcp.call_tool("focus_window", {"title_regex": 'say "hi" \\[ok\\]'})
            )[0].text
        )
        assert fw_q["ok"] is True
        assert fw_q["selector"] == '[title="say \\"hi\\" \\[ok\\]"]'

        fw_miss = json.loads(
            asyncio.run(sway_server.mcp.call_tool("focus_window", {"app_id_regex": "missing"}))[0].text
        )
        assert fw_miss["ok"] is False

        with pytest.raises(Exception, match="exactly one selector"):
            asyncio.run(sway_server.mcp.call_tool("focus_window", {}))
        with pytest.raises(Exception, match="exactly one selector"):
            asyncio.run(sway_server.mcp.call_tool("focus_window", {"con_id": 9, "pid": 1234}))
        with pytest.raises(Exception, match="control characters"):
            asyncio.run(sway_server.mcp.call_tool("focus_window", {"title_regex": "a\nb"}))
        with pytest.raises(Exception, match="trailing backslash"):
            asyncio.run(sway_server.mcp.call_tool("focus_window", {"title_regex": "foo\\"}))
    finally:
        sway_server.reset_runtime()


def test_run_sway_mcp_launcher_stdio_handshake() -> None:
    assert RUN_SWAY_MCP.exists()
    init_req = json.dumps(
        {
            "jsonrpc": "2.0",
            "id": 1,
            "method": "initialize",
            "params": {
                "protocolVersion": "2024-11-05",
                "capabilities": {},
                "clientInfo": {"name": "pytest", "version": "0.1"},
            },
        }
    )
    inited = json.dumps({"jsonrpc": "2.0", "method": "notifications/initialized"})
    list_req = json.dumps({"jsonrpc": "2.0", "id": 2, "method": "tools/list", "params": {}})

    proc = subprocess.Popen(
        [str(RUN_SWAY_MCP)],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        bufsize=1,
        env={**os.environ, "PYTHON": sys.executable},
    )
    try:
        assert proc.stdin is not None and proc.stdout is not None
        proc.stdin.write(f"{init_req}\n")
        proc.stdin.flush()
        r1 = json.loads(proc.stdout.readline())
        assert r1["id"] == 1
        assert r1["result"]["serverInfo"]["name"] == "sway"

        proc.stdin.write(f"{inited}\n{list_req}\n")
        proc.stdin.flush()
        r2 = json.loads(proc.stdout.readline())
        assert r2["id"] == 2
        assert {t["name"] for t in r2["result"]["tools"]} == EXPECTED_SWAY_TOOLS
    finally:
        if proc.stdin is not None:
            proc.stdin.close()
        proc.wait(timeout=10.0)
        stderr = proc.stderr.read() if proc.stderr is not None else ""
    assert proc.returncode == 0, f"stderr={stderr!r}"


# ---------------------------------------------------------------------------
# 4. Real live headless Sway end-to-end integration test
# ---------------------------------------------------------------------------


_GTK_E2E_SCRIPT = r"""
import json, sys, gi
gi.require_version("Gdk", "3.0")
gi.require_version("Gtk", "3.0")
from gi.repository import Gdk, Gtk

def emit(obj):
    sys.stdout.write(json.dumps(obj) + "\n")
    sys.stdout.flush()

class App(Gtk.Window):
    def __init__(self):
        super().__init__(title="sway-e2e-win")
        self.set_default_size(1280, 720)
        self.entry = Gtk.Entry()
        self.entry.connect("changed", lambda e: emit({"type": "text", "text": e.get_text()}))
        self.entry.connect("button-press-event", lambda w, e: (emit({"type": "click", "button": int(e.button)}), False)[1])
        self.add(self.entry)
        self.connect("destroy", Gtk.main_quit)
        self.show_all()
        self.entry.grab_focus()
        emit({"type": "ready"})

App()
Gtk.main()
"""


@pytest.mark.skipif(
    not (
        shutil.which("sway")
        and shutil.which("grim")
        and shutil.which("wl-copy")
        and shutil.which("wl-paste")
        and HYPR_INPUT_BIN.exists()
    ),
    reason="requires sway, grim, wl-clipboard, and built native/hypr-input",
)
def test_sway_server_live_headless_e2e(monkeypatch: pytest.MonkeyPatch) -> None:
    """Full end-to-end verification against an isolated headless Sway instance."""
    with tempfile.TemporaryDirectory(prefix="sway-mcp-e2e-") as tmp:
        os.chmod(tmp, 0o700)
        conf = Path(tmp) / "sway.conf"
        conf.write_text(
            "\n".join(
                [
                    "xwayland disable",
                    "output HEADLESS-1 resolution 1280x720 position 0 0",
                    "default_border none",
                    "default_floating_border none",
                    "seat * fallback true",
                ]
            )
            + "\n",
            encoding="utf-8",
        )
        base_env = {
            k: v
            for k, v in os.environ.items()
            if k
            not in {
                "WAYLAND_DISPLAY",
                "DISPLAY",
                "HYPRLAND_INSTANCE_SIGNATURE",
                "SWAYSOCK",
                "I3SOCK",
                "XDG_CURRENT_DESKTOP",
            }
        }
        sway_env = {
            **base_env,
            "XDG_RUNTIME_DIR": tmp,
            "WLR_BACKENDS": "headless",
            "WLR_RENDERER": "pixman",
            "WLR_LIBINPUT_NO_DEVICES": "1",
            "NO_AT_BRIDGE": "1",
            "LANG": "C.UTF-8",
            "LC_ALL": "C.UTF-8",
        }
        sway_proc = subprocess.Popen(
            ["sway", "-c", str(conf)],
            env=sway_env,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        win_proc: subprocess.Popen[str] | None = None
        sway_server.reset_runtime()
        try:
            # Wait for auto-discoverable live sockets inside isolated tmp dir.
            session: SwaySession | None = None
            for _ in range(60):
                try:
                    cand = SwaySession.discover({"XDG_RUNTIME_DIR": tmp})
                    if cand.wayland_display:
                        session = cand
                        break
                except SwayIPCError:
                    pass
                time.sleep(0.1)
            assert session is not None, "headless sway failed to advertise sockets"

            # Launch a real GTK3 Wayland window into this isolated Sway.
            win_env = {**session.env(), "GDK_BACKEND": "wayland", "NO_AT_BRIDGE": "1"}
            win_proc = subprocess.Popen(
                [sys.executable, "-u", "-c", _GTK_E2E_SCRIPT],
                env=win_env,
                stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL,
                text=True,
                bufsize=1,
            )
            ev_queue: queue.Queue[dict[str, Any]] = queue.Queue()

            def _pump_win() -> None:
                assert win_proc is not None and win_proc.stdout is not None
                for raw in win_proc.stdout:
                    raw = raw.strip()
                    if raw:
                        ev_queue.put(json.loads(raw))

            threading.Thread(target=_pump_win, daemon=True).start()

            # Configure sway_server with auto-discovered SwayIPC on isolated env.
            monkeypatch.setenv("XDG_RUNTIME_DIR", tmp)
            monkeypatch.delenv("SWAYSOCK", raising=False)
            monkeypatch.delenv("I3SOCK", raising=False)
            monkeypatch.delenv("WAYLAND_DISPLAY", raising=False)
            sway_server.configure_runtime(ipc=SwayIPC(session=session))

            # Wait until Sway tree reports our GTK window.
            windows: list[dict[str, Any]] = []
            for _ in range(60):
                lw = json.loads(asyncio.run(sway_server.mcp.call_tool("list_windows", {}))[0].text)
                windows = lw["windows"]
                if any(w["title"] == "sway-e2e-win" for w in windows):
                    break
                time.sleep(0.1)
            win = next(w for w in windows if w["title"] == "sway-e2e-win")
            con_id = win["con_id"]

            # 1) get_state
            st = json.loads(asyncio.run(sway_server.mcp.call_tool("get_state", {}))[0].text)
            assert st["coord_space"]["width"] == 1280
            assert st["coord_space"]["height"] == 720
            assert st["active_window"]["con_id"] == con_id
            assert st["cursor"] is None

            # 2) swaymsg queries + workspace switch + focus_window back
            ws_q = json.loads(
                asyncio.run(sway_server.mcp.call_tool("swaymsg", {"command": "get_workspaces"}))[0].text
            )
            assert ws_q["ok"] is True
            assert any(w["name"] == "1" for w in ws_q["output"])

            sw2 = json.loads(
                asyncio.run(sway_server.mcp.call_tool("swaymsg", {"command": "workspace number 2"}))[0].text
            )
            assert sw2["ok"] is True

            st2 = json.loads(asyncio.run(sway_server.mcp.call_tool("get_state", {}))[0].text)
            assert st2["active_workspace"]["name"] == "2"
            assert st2["active_window"] is None

            fw = json.loads(
                asyncio.run(sway_server.mcp.call_tool("focus_window", {"con_id": con_id}))[0].text
            )
            assert fw["ok"] is True
            assert fw["active_window"]["con_id"] == con_id

            # 3) screenshot (grim -t ppm -c -> WebP with grid + mark) & zoom (PNG)
            shot = asyncio.run(
                sway_server.mcp.call_tool(
                    "screenshot", {"format": "webp", "grid": 100, "mark_x": 300, "mark_y": 200}
                )
            )
            assert isinstance(shot[0], ImageContent)
            assert shot[0].mimeType == "image/webp"
            img = PILImage.open(io.BytesIO(base64.b64decode(shot[0].data)))
            assert img.size == (1280, 720)
            meta = json.loads(shot[1].text)
            assert meta["width"] == 1280 and meta["height"] == 720

            zm = asyncio.run(
                sway_server.mcp.call_tool(
                    "zoom", {"x": 100, "y": 100, "width": 200, "height": 150, "format": "png"}
                )
            )
            assert isinstance(zm[0], ImageContent)
            assert zm[0].mimeType == "image/png"
            zimg = PILImage.open(io.BytesIO(base64.b64decode(zm[0].data)))
            assert zimg.size == (200, 150)

            # 4) clipboard round-trip with Polish UTF-8
            sample_pl = "zażółć gęślą jaźń"
            asyncio.run(
                sway_server.mcp.call_tool("clipboard", {"action": "set", "text": sample_pl})
            )
            got = json.loads(
                asyncio.run(sway_server.mcp.call_tool("clipboard", {"action": "get"}))[0].text
            )
            assert got["text"] == sample_pl

            # 5) act(): type-first on a bare headless seat (verifies first keystroke is not
            #    dropped right after lazy daemon spawn), then click + Polish clipboard paste.
            act_res = asyncio.run(
                sway_server.mcp.call_tool(
                    "act",
                    {
                        "actions": [
                            {"type": "type", "text": "hi ", "method": "keyboard"},
                            {"type": "click", "x": 640, "y": 360},
                            {"type": "type", "text": "żółć", "method": "clipboard"},
                        ],
                        "screenshot": True,
                        "settle_ms": 100,
                    },
                )
            )
            assert len(act_res) == 2
            assert isinstance(act_res[0], ImageContent)
            act_meta = json.loads(act_res[1].text)
            assert act_meta["ok"] is True
            assert act_meta["executed"] == 3

            # Verify the GTK Entry actually received both keyboard + clipboard text (incl. 'h')
            seen_texts: list[str] = []
            deadline = time.monotonic() + 3.0
            while time.monotonic() < deadline:
                if "hi żółć" in seen_texts:
                    break
                try:
                    ev = ev_queue.get(timeout=0.1)
                except queue.Empty:
                    continue
                if ev.get("type") == "text":
                    seen_texts.append(ev["text"])
            assert "hi żółć" in seen_texts, f"Expected 'hi żółć', saw {seen_texts!r}"

            # Original clipboard must still be intact after clipboard paste!
            got_after = json.loads(
                asyncio.run(sway_server.mcp.call_tool("clipboard", {"action": "get"}))[0].text
            )
            assert got_after["text"] == sample_pl

            asyncio.run(sway_server.mcp.call_tool("clipboard", {"action": "clear"}))
            got_cleared = json.loads(
                asyncio.run(sway_server.mcp.call_tool("clipboard", {"action": "get"}))[0].text
            )
            assert got_cleared["text"] == ""

            # 6) Live Sway restart recovery: restart Sway in the same XDG_RUNTIME_DIR and
            #    verify the VERY FIRST act() succeeds without manual retry.
            win_proc.terminate()
            win_proc.wait(timeout=2)
            win_proc = None
            sway_proc.terminate()
            sway_proc.wait(timeout=5)

            # Switch to auto-discovered SwayIPC pointing at the dead socket to test full recovery.
            sway_proc = subprocess.Popen(
                ["sway", "-c", str(conf)],
                env=sway_env,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            for _ in range(60):
                try:
                    cand = SwaySession.discover({"XDG_RUNTIME_DIR": tmp})
                    if cand.swaysock != session.swaysock:
                        break
                except SwayIPCError:
                    pass
                time.sleep(0.1)

            # Note: session above was auto_discovered=True, so the existing SwayIPC +
            # InputClient must both recover on the very first act() call!
            rec_res = asyncio.run(
                sway_server.mcp.call_tool(
                    "act",
                    {
                        "actions": [{"type": "move", "x": 100, "y": 100}],
                        "screenshot": False,
                        "settle_ms": 0,
                    },
                )
            )
            rec_meta = json.loads(rec_res[0].text)
            assert rec_meta["ok"] is True, f"First act after Sway restart failed: {rec_meta!r}"
            assert rec_meta["executed"] == 1
        finally:
            sway_server.reset_runtime()
            if win_proc is not None:
                win_proc.terminate()
                try:
                    win_proc.wait(timeout=2)
                except subprocess.TimeoutExpired:
                    win_proc.kill()
            sway_proc.terminate()
            try:
                sway_proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                sway_proc.kill()
