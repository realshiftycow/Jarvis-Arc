#!/usr/bin/env python3
# /// script
# requires-python = ">=3.11"
# dependencies = ["aiortc", "pillow", "numpy"]
# ///
"""Live Skydive WebRTC + SkydiveEvents/1 probe (direct or via HTTP/SOCKS5 proxy).

Supports direct connections (`--no-proxy`) or routing OpenAI HTTP signaling and
WebRTC UDP traffic through an HTTP CONNECT + SOCKS5 UDP ASSOCIATE proxy.
"""

from __future__ import annotations

import argparse
import asyncio
import fractions
import json
import logging
import os
import socket
import struct
import subprocess
import tempfile
import time
import uuid
from typing import Any

import aioice.ice as aioice_ice
import aiortc.codecs.h264 as aiortc_h264
import aiortc.rtcrtpsender as aiortc_sender
import av
import numpy as np
from aiortc import (
    AudioStreamTrack,
    RTCConfiguration,
    RTCPeerConnection,
    RTCSessionDescription,
    VideoStreamTrack,
)
from aiortc.rtcrtpsender import RTCRtpSender
from PIL import Image, ImageDraw, ImageFont

log = logging.getLogger("skydive-probe")

DEFAULT_PROXY_HOST = os.environ.get("SKYDIVE_PROXY_HOST", "127.0.0.1")
DEFAULT_PROXY_PORT = int(os.environ.get("SKYDIVE_PROXY_PORT", "1080"))
CLIENT_VERSION = "26.1213.1002518"
REALTIME_SD_URL = "https://chatgpt.com/realtime/sd"
PRIMARY_DOT_URL = "https://chatgpt.com/backend-api/tbo/primary"

# Over WireGuard (MTU 1280), keep H.264 RTP payloads under 1050 bytes
# so RTP(12) + SRTP(16) + SOCKS5(10) + UDP/IP(28) stays well below 1280.
WG_SAFE_H264_PACKET_MAX = 1050

_ACTIVE_PROXY_HOST = DEFAULT_PROXY_HOST
_ACTIVE_PROXY_PORT = DEFAULT_PROXY_PORT


class Socks5UdpTransport:
    """asyncio.DatagramTransport facade tunneling all UDP via SOCKS5 UDP ASSOCIATE."""

    def __init__(
        self,
        raw_transport: asyncio.DatagramTransport,
        relay_addr: tuple[str, int],
        tcp_writer: asyncio.StreamWriter,
    ) -> None:
        self._raw = raw_transport
        self._relay_addr = relay_addr
        self._tcp_writer = tcp_writer
        self._closing = False

    def sendto(self, data: bytes, addr: tuple[str, int] | None = None) -> None:
        if self._closing or addr is None:
            return
        host, port = addr[0], addr[1]
        try:
            ip_bytes = socket.inet_aton(host)
        except OSError:
            return
        header = b"\x00\x00\x00\x01" + ip_bytes + struct.pack("!H", port)
        self._raw.sendto(header + data, self._relay_addr)

    def get_extra_info(self, name: str, default: Any = None) -> Any:
        return self._raw.get_extra_info(name, default)

    def is_closing(self) -> bool:
        return self._closing

    def close(self) -> None:
        if self._closing:
            return
        self._closing = True
        self._raw.close()
        try:
            self._tcp_writer.close()
        except Exception:
            pass


class Socks5UdpInnerProtocol(asyncio.DatagramProtocol):
    def __init__(self, target_protocol: aioice_ice.StunProtocol) -> None:
        self.target = target_protocol

    def connection_made(self, transport: asyncio.BaseTransport) -> None:
        pass

    def datagram_received(self, data: bytes, addr: tuple[Any, ...]) -> None:
        if len(data) < 10:
            return
        _, frag, atyp = struct.unpack("!HBB", data[:4])
        if frag != 0:
            return
        if atyp == 1:
            src_ip = socket.inet_ntoa(data[4:8])
            src_port = struct.unpack("!H", data[8:10])[0]
            payload = data[10:]
        elif atyp == 4:
            if len(data) < 22:
                return
            src_ip = socket.inet_ntop(socket.AF_INET6, data[4:20])
            src_port = struct.unpack("!H", data[20:22])[0]
            payload = data[22:]
        else:
            return
        self.target.datagram_received(payload, (src_ip, src_port))

    def error_received(self, exc: Exception) -> None:
        self.target.error_received(exc)

    def connection_lost(self, exc: Exception | None) -> None:
        self.target.connection_lost(exc)


async def open_socks5_udp(
    proxy_host: str, proxy_port: int, target_protocol: aioice_ice.StunProtocol
) -> Socks5UdpTransport:
    reader, writer = await asyncio.open_connection(proxy_host, proxy_port)
    writer.write(b"\x05\x01\x00")
    await writer.drain()
    if await reader.readexactly(2) != b"\x05\x00":
        writer.close()
        raise RuntimeError("SOCKS5 greeting rejected")

    writer.write(b"\x05\x03\x00\x01\x00\x00\x00\x00\x00\x00")
    await writer.drain()
    head = await reader.readexactly(4)
    if head[0] != 5 or head[1] != 0:
        writer.close()
        raise RuntimeError(f"SOCKS5 UDP ASSOCIATE failed: {head!r}")

    atyp = head[3]
    if atyp == 1:
        bnd_ip = socket.inet_ntoa(await reader.readexactly(4))
    elif atyp == 4:
        bnd_ip = socket.inet_ntop(socket.AF_INET6, await reader.readexactly(16))
    elif atyp == 3:
        n = (await reader.readexactly(1))[0]
        bnd_ip = (await reader.readexactly(n)).decode()
    else:
        writer.close()
        raise RuntimeError(f"Unsupported SOCKS5 ATYP: {atyp}")
    bnd_port = struct.unpack("!H", await reader.readexactly(2))[0]
    if bnd_ip in ("0.0.0.0", "::"):
        bnd_ip = proxy_host

    loop = asyncio.get_running_loop()
    inner = Socks5UdpInnerProtocol(target_protocol)
    raw_transport, _ = await loop.create_datagram_endpoint(lambda: inner, local_addr=("0.0.0.0", 0))
    wrapped = Socks5UdpTransport(raw_transport, (bnd_ip, bnd_port), writer)
    target_protocol.connection_made(wrapped)
    return wrapped


async def _socks5_get_component_candidates(
    self: aioice_ice.Connection, component: int, addresses: list[str], timeout: int = 5
) -> list[aioice_ice.Candidate]:
    protocol = aioice_ice.StunProtocol(self)
    wrapped = await open_socks5_udp(_ACTIVE_PROXY_HOST, _ACTIVE_PROXY_PORT, protocol)
    sockname = wrapped.get_extra_info("sockname")
    protocol.local_candidate = aioice_ice.Candidate(
        foundation=aioice_ice.candidate_foundation("host", "udp", _ACTIVE_PROXY_HOST),
        component=component,
        transport="udp",
        priority=aioice_ice.candidate_priority(component, "host"),
        host=_ACTIVE_PROXY_HOST,
        port=sockname[1],
        type="host",
    )
    self._protocols.append(protocol)
    return [protocol.local_candidate]


def configure_ice_consent() -> None:
    # Server UDP relays intermittently drop client forwarding state; fast client
    # STUN consent checks rebuild the mapping from the ICE ufrag within ~0.5 s.
    aioice_ice.CONSENT_INTERVAL = 0.5
    aioice_ice.CONSENT_FAILURES = 60


def install_socks5_ice_patch(proxy_host: str, proxy_port: int) -> None:
    global _ACTIVE_PROXY_HOST, _ACTIVE_PROXY_PORT
    _ACTIVE_PROXY_HOST = proxy_host
    _ACTIVE_PROXY_PORT = proxy_port
    aioice_ice.Connection.get_component_candidates = _socks5_get_component_candidates  # type: ignore[method-assign]
    aioice_ice.get_host_addresses = lambda use_ipv4=True, use_ipv6=True: [proxy_host]
    configure_ice_consent()


def install_clean_h264_patch(bitrate: int = 1_200_000, keyint: int = 10, fps: int = 30) -> None:
    """Configure aiortc's H.264 encoder for single-slice, no-SEI, MTU-safe WebRTC frames."""
    aiortc_h264.PACKET_MAX = WG_SAFE_H264_PACKET_MAX
    # Raise aiortc's 128-packet RTP history (~0.18 s at 6 Mbps) so NACK can
    # refill short <= 0.5 s relay recovery gaps.
    aiortc_sender.RTP_HISTORY_SIZE = 1024

    def _clean_encode_frame(self, frame: av.VideoFrame, force_keyframe: bool):
        if self.codec and (frame.width != self.codec.width or frame.height != self.codec.height):
            self.reset()
        if self.codec is None:
            self.codec = av.CodecContext.create("libx264", "w")
            self.codec.width = frame.width
            self.codec.height = frame.height
            self.codec.bit_rate = bitrate
            self.codec.pix_fmt = "yuv420p"
            self.codec.framerate = fractions.Fraction(fps, 1)
            self.codec.time_base = fractions.Fraction(1, fps)
            self.codec.thread_count = 1
            level = "4.0" if frame.width * frame.height > 1280 * 720 else "3.1"
            max_kbps = max(200, bitrate // 1000)
            buf_kbps = max(500, max_kbps)
            self.codec.options = {
                "tune": "zerolatency",
                "preset": "ultrafast",
                "profile": "baseline",
                "level": level,
                "x264-params": (
                    f"threads=1:slices=1:bframes=0:repeat-headers=1:annexb=1:"
                    f"keyint={keyint}:min-keyint={keyint}:scenecut=0:"
                    f"vbv-maxrate={max_kbps}:vbv-bufsize={buf_kbps}"
                ),
            }
        frame.pict_type = av.video.frame.PictureType.I if force_keyframe else av.video.frame.PictureType.NONE
        data = b"".join(bytes(pkt) for pkt in self.codec.encode(frame))
        for nal in self._split_bitstream(data):
            if nal and (nal[0] & 0x1F) == 6:
                continue  # Strip x264 SEI NALs
            yield nal

    aiortc_h264.H264Encoder._encode_frame = _clean_encode_frame  # type: ignore[method-assign]


class SyntheticDesktopTrack(VideoStreamTrack):
    """Generates a live test desktop stream with a clickable button and moving cursor."""

    kind = "video"

    def __init__(self, width: int = 1280, height: int = 720, fps: int = 2) -> None:
        super().__init__()
        self.width = width
        self.height = height
        self.fps = fps
        self.frame_idx = 0
        self.t0: float | None = None
        self.cursor_x = width // 8
        self.cursor_y = height * 3 // 4
        self.button_box = (int(width * 0.67), int(height * 0.21), int(width * 0.86), int(height * 0.37))
        self.button_code = "4829"
        self.clicked = False
        self.typed = ""
        self.last_action = "none"
        try:
            self.font = ImageFont.truetype("/usr/share/fonts/TTF/DejaVuSans-Bold.ttf", 36)
        except Exception:
            self.font = ImageFont.load_default()

    def apply_cursor(self, x: float, y: float, click: bool = False) -> None:
        self.cursor_x = int(max(0, min(self.width - 1, round(x))))
        self.cursor_y = int(max(0, min(self.height - 1, round(y))))
        if click:
            x1, y1, x2, y2 = self.button_box
            if x1 <= self.cursor_x <= x2 and y1 <= self.cursor_y <= y2:
                self.clicked = True
                self.last_action = f"clicked button ({self.cursor_x},{self.cursor_y})"
            else:
                self.last_action = f"clicked ({self.cursor_x},{self.cursor_y})"
        else:
            self.last_action = f"moved ({self.cursor_x},{self.cursor_y})"

    async def recv(self) -> av.VideoFrame:
        if self.t0 is None:
            self.t0 = time.monotonic()
        target_t = self.t0 + self.frame_idx / self.fps
        now = time.monotonic()
        if target_t > now:
            await asyncio.sleep(target_t - now)

        img = Image.new("RGB", (self.width, self.height), color=(28, 32, 42))
        draw = ImageDraw.Draw(img)
        draw.rectangle([0, 0, self.width, 52], fill=(18, 20, 28))
        draw.text((20, 8), f"Skydive Probe {self.width}x{self.height} | typed={self.typed} | f={self.frame_idx}", fill=(220, 225, 235), font=self.font)

        x1, y1, x2, y2 = self.button_box
        btn_color = (40, 175, 80) if self.clicked else (215, 45, 45)
        btn_text = "OK!" if self.clicked else self.button_code
        draw.rectangle([x1, y1, x2, y2], fill=btn_color, outline=(255, 255, 255), width=4)
        draw.text((x1 + 55, y1 + 35), btn_text, fill=(255, 255, 255), font=self.font)

        cx, cy = self.cursor_x, self.cursor_y
        arrow = [(cx, cy), (cx, cy + 26), (cx + 8, cy + 19), (cx + 19, cy + 19)]
        draw.polygon(arrow, fill=(255, 255, 255), outline=(0, 0, 0))

        frame = av.VideoFrame.from_ndarray(np.asarray(img), format="rgb24")
        frame.pts = int((time.monotonic() - self.t0) * 90000)
        frame.time_base = fractions.Fraction(1, 90000)
        self.frame_idx += 1
        return frame


class SilentStereoAudioTrack(AudioStreamTrack):
    """48 kHz stereo silence matching Skydive's DirectAudioDevice format."""

    kind = "audio"

    def __init__(self) -> None:
        super().__init__()
        self.sample_rate = 48000
        self.samples_per_frame = 960  # 20 ms
        self.pts = 0
        self.t0: float | None = None

    async def recv(self) -> av.AudioFrame:
        if self.t0 is None:
            self.t0 = time.monotonic()
        target_t = self.t0 + (self.pts / self.sample_rate)
        now = time.monotonic()
        if target_t > now:
            await asyncio.sleep(target_t - now)
        arr = np.zeros((1, self.samples_per_frame * 2), dtype=np.int16)
        frame = av.AudioFrame.from_ndarray(arr, format="s16", layout="stereo")
        frame.sample_rate = self.sample_rate
        frame.pts = self.pts
        frame.time_base = fractions.Fraction(1, self.sample_rate)
        self.pts += self.samples_per_frame
        return frame


def fetch_credentials(args: argparse.Namespace) -> tuple[str, str]:
    token = args.token or os.environ.get("SKYDIVE_TOKEN")
    acct_id = args.account_id or os.environ.get("SKYDIVE_ACCOUNT_ID")
    if token and acct_id:
        return token, acct_id
    raise RuntimeError("Provide --token and --account-id (or set SKYDIVE_TOKEN and SKYDIVE_ACCOUNT_ID)")


def curl_request(
    method: str, url: str, headers: dict[str, str], proxy_url: str | None, body: str | None = None
) -> tuple[str, dict[str, str], str]:
    cmd = ["curl", "-sS", "-i", "--max-time", "25"]
    if proxy_url:
        cmd += ["--proxy", proxy_url]
    else:
        cmd += ["--noproxy", "*"]
    cmd += ["-X", method, url]
    header_lines: list[str] = []
    for k, v in headers.items():
        if any(c in k or c in v for c in ("\r", "\n")):
            raise ValueError(f"Invalid newline in HTTP header {k!r}")
        header_lines.append(f"{k}: {v}")
    stdin_bytes = body.encode("utf-8") if body is not None else None
    if stdin_bytes is not None:
        cmd += ["-H", "Expect:", "--data-binary", "@-"]
    with tempfile.NamedTemporaryFile(mode="w", encoding="utf-8", prefix="skydive-hdr-", delete=True) as hdr_file:
        if header_lines:
            hdr_file.write("\n".join(header_lines) + "\n")
            hdr_file.flush()
            cmd += ["-H", f"@{hdr_file.name}"]
        proc = subprocess.run(
            cmd,
            input=stdin_bytes,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            check=False,
        )
    if proc.returncode != 0:
        err = proc.stderr.decode("utf-8", errors="replace").strip()
        raise RuntimeError(f"curl {method} {url} failed (exit {proc.returncode}): {err}")
    out = proc.stdout.decode("utf-8", errors="replace")
    parts = out.split("\r\n\r\n")
    if parts[0].startswith("HTTP/1.1 200 Connection established"):
        hdr_block, resp_body = parts[1], "\r\n\r\n".join(parts[2:])
    else:
        hdr_block, resp_body = parts[0], "\r\n\r\n".join(parts[1:])
    lines = hdr_block.splitlines()
    status = lines[0] if lines else ""
    hdrs: dict[str, str] = {}
    for line in lines[1:]:
        if ":" in line:
            k, v = line.split(":", 1)
            hdrs[k.strip().lower()] = v.strip()
    return status, hdrs, resp_body


def fetch_primary_dot_id(token: str, acct_id: str, proxy_url: str | None) -> str | None:
    status, _, body = curl_request(
        "GET",
        PRIMARY_DOT_URL,
        {
            "Authorization": f"Bearer {token}",
            "ChatGPT-Account-ID": acct_id,
            "OAI-Client-Version": CLIENT_VERSION,
            "User-Agent": "Skydive/1.0 (macOS)",
            "X-OpenAI-Product-Sku": "aeon",
            "Accept": "application/json",
        },
        proxy_url,
    )
    if "200" not in status:
        return None
    return json.loads(body).get("selection", {}).get("aeon_id")


def handle_commands(ev: dict[str, Any], video_track: SyntheticDesktopTrack, send_dc) -> None:
    results = []
    for upd in ev.get("updates", []):
        if upd.get("op") != "ready":
            continue
        cid = upd.get("command_id")
        cmd = upd.get("command", {})
        ctype = cmd.get("type", "")
        if ctype == "computer.move":
            x_obj, y_obj = cmd.get("x"), cmd.get("y")
            nx = x_obj["absolute"] if isinstance(x_obj, dict) and "absolute" in x_obj else (
                video_track.cursor_x + x_obj["relative"] if isinstance(x_obj, dict) and "relative" in x_obj else video_track.cursor_x
            )
            ny = y_obj["absolute"] if isinstance(y_obj, dict) and "absolute" in y_obj else (
                video_track.cursor_y + y_obj["relative"] if isinstance(y_obj, dict) and "relative" in y_obj else video_track.cursor_y
            )
            video_track.apply_cursor(nx, ny, click=False)
        elif ctype == "computer.click":
            video_track.apply_cursor(video_track.cursor_x, video_track.cursor_y, click=True)
        elif ctype == "computer.text":
            video_track.typed += str(cmd.get("text", ""))
        elif ctype == "computer.confirm":
            # Interactive user review gate; acking as a normal command returns invalid_result
            continue
        results.append({
            "command_id": cid,
            "status": "succeeded",
            "timestamp": round(time.monotonic(), 6),
        })
    if results:
        send_dc({
            "type": "computer.command.results",
            "event_id": str(uuid.uuid4()),
            "results": results,
        })


async def run_probe(args: argparse.Namespace) -> None:
    if args.no_proxy:
        proxy_url = None
    else:
        install_socks5_ice_patch(args.proxy_host, args.proxy_port)
        proxy_url = f"http://{args.proxy_host}:{args.proxy_port}"
    install_clean_h264_patch(bitrate=args.bitrate)
    token, acct_id = fetch_credentials(args)

    dot_id = args.dot_id
    if args.use_primary_dot and not dot_id:
        dot_id = await asyncio.to_thread(fetch_primary_dot_id, token, acct_id, proxy_url)
        log.info("Primary dot_id: %s", dot_id)

    pc = RTCPeerConnection(RTCConfiguration(iceServers=[]))

    audio_tx = pc.addTransceiver("audio", direction="sendrecv")
    opus_codecs = [c for c in RTCRtpSender.getCapabilities("audio").codecs if c.mimeType.lower() == "audio/opus"]
    if opus_codecs:
        audio_tx.setCodecPreferences(opus_codecs)

    video_tx = pc.addTransceiver("video", direction="sendonly")
    h264_codecs = [c for c in RTCRtpSender.getCapabilities("video").codecs if c.mimeType.lower() == "video/h264"]
    if h264_codecs:
        video_tx.setCodecPreferences(h264_codecs)

    dc = pc.createDataChannel("", negotiated=True, id=0, ordered=True)

    video_track = SyntheticDesktopTrack(width=args.width, height=args.height, fps=args.fps)
    remote_audio_frames = 0

    @pc.on("track")
    def on_track(track):
        log.info("Remote track received: kind=%s id=%s", track.kind, track.id)

        async def consume():
            nonlocal remote_audio_frames
            try:
                while True:
                    await track.recv()
                    remote_audio_frames += 1
            except Exception as exc:
                log.debug("Remote track %s ended: %s: %s", track.kind, type(exc).__name__, exc)

        asyncio.create_task(consume())

    session_created_ev = asyncio.Event()
    dc_closed_ev = asyncio.Event()
    received_events: list[dict[str, Any]] = []
    event_file = open(args.log_events, "w", encoding="utf-8") if args.log_events else None

    @dc.on("open")
    def on_open():
        log.info("DataChannel OPEN (id=%s negotiated=%s)", dc.id, dc.negotiated)

    @dc.on("close")
    def on_close():
        log.info("DataChannel CLOSED")
        dc_closed_ev.set()

    def send_dc(obj: dict[str, Any]) -> None:
        raw = json.dumps(obj)
        log.info("DC SEND: %s", raw)
        if event_file:
            event_file.write(json.dumps({"dir": "tx", "ts": time.time(), "event": obj}) + "\n")
            event_file.flush()
        dc.send(raw)

    @dc.on("message")
    def on_message(msg: str | bytes):
        text = msg.decode("utf-8", errors="replace") if isinstance(msg, bytes) else msg
        try:
            ev = json.loads(text)
        except json.JSONDecodeError:
            log.info("DC RECV RAW: %s", text[:1000])
            return
        received_events.append(ev)
        if event_file:
            event_file.write(json.dumps({"dir": "rx", "ts": time.time(), "event": ev}) + "\n")
            event_file.flush()

        ev_type = ev.get("type")
        log.info("DC RECV [%s]: %s", ev_type, json.dumps(ev)[:2000])

        if ev_type == "session.created":
            session_created_ev.set()
        elif ev_type == "computer.commands" and args.auto_ack:
            handle_commands(ev, video_track, send_dc)
        elif ev_type == "tool.call" and args.auto_ack:
            send_dc({
                "type": "tool.result.submit",
                "event_id": str(uuid.uuid4()),
                "call_id": ev.get("call_id"),
                "status": "succeeded",
                "output": json.dumps({"os": "Linux", "desktop": "Hyprland", "resolution": f"{args.width}x{args.height}"}),
            })

    offer = await pc.createOffer()
    await pc.setLocalDescription(offer)

    computer_obj: dict[str, Any] = {
        "platform": args.platform,
        "reasoning_effort": args.reasoning_effort,
        "timing": {
            "sleep_mode": args.sleep_mode,
            "client_monotonic": True,
            "client_action_freshness": True,
        },
    }
    if args.command_extensions:
        computer_obj["command_extensions"] = args.command_extensions.split(",")
    if args.previews:
        computer_obj["previews"] = args.previews.split(",")
    if args.inspect:
        computer_obj["inspect"] = True

    session_obj: dict[str, Any] = {
        "type": "skydive",
        "computer": computer_obj,
    }
    if args.frame_telemetry:
        session_obj["frame_telemetry"] = True
    if args.context is not None:
        session_obj["context"] = args.context
    elif args.prompt:
        session_obj["context"] = (
            f"Screen: {args.width}x{args.height}. Coordinates are pixels in the image.\n"
            "Cursor motion\nThe Cursor speed preset at session start is fast. Fast moves immediately."
        )
    if args.model:
        session_obj["model"] = args.model
    if dot_id:
        session_obj["dot_id"] = dot_id
    if args.extra_session_json:
        session_obj.update(json.loads(args.extra_session_json))

    body = json.dumps({
        "session": session_obj,
        "transport": {
            "type": "webrtc",
            "dcid": 0,
            "sdp": pc.localDescription.sdp,
        },
    })

    t0 = time.monotonic()
    status, _, resp_body = await asyncio.to_thread(
        curl_request,
        "POST",
        REALTIME_SD_URL,
        {
            "Authorization": f"Bearer {token}",
            "ChatGPT-Account-ID": acct_id,
            "OAI-Client-Version": CLIENT_VERSION,
            "User-Agent": "Skydive/1.0 (macOS) SkydiveEvents/1",
            "Content-Type": "application/json",
        },
        proxy_url,
        body,
    )
    log.info("POST /realtime/sd -> %s (%.0f ms)", status, (time.monotonic() - t0) * 1000)
    resp = json.loads(resp_body)
    if "transport" not in resp:
        log.error("Signaling error: %s", json.dumps(resp, indent=2))
        await pc.close()
        return

    log.info("HTTP session response: %s", json.dumps(resp.get("session")))
    await pc.setRemoteDescription(RTCSessionDescription(sdp=resp["transport"]["sdp"], type="answer"))

    try:
        await asyncio.wait_for(session_created_ev.wait(), timeout=15)
    except asyncio.TimeoutError:
        log.warning("Timed out waiting for session.created")

    if session_created_ev.is_set():
        # Attach media after SCTP is established to avoid CookieAck contention in aiortc
        if not args.no_video:
            video_tx.sender.replaceTrack(video_track)
        if args.send_silence_audio:
            audio_tx.sender.replaceTrack(SilentStereoAudioTrack())
        if args.prompt:
            await asyncio.sleep(args.pre_prompt_delay)
            send_dc({
                "type": "input.text.append",
                "event_id": str(uuid.uuid4()),
                "text": args.prompt,
                "source": "typed",
                "submission_id": str(uuid.uuid4()),
            })

    try:
        await asyncio.wait_for(dc_closed_ev.wait(), timeout=args.duration)
    except asyncio.TimeoutError:
        pass

    stats = await pc.getStats()
    rx_audio_pkts = 0
    rx_audio_bytes = 0
    tx_video_pkts = 0
    for st in stats.values():
        if st.type == "inbound-rtp" and getattr(st, "kind", None) == "audio":
            rx_audio_pkts += getattr(st, "packetsReceived", 0)
            rx_audio_bytes += getattr(st, "bytesReceived", 0)
        elif st.type == "outbound-rtp" and getattr(st, "kind", None) == "video":
            tx_video_pkts += getattr(st, "packetsSent", 0)

    log.info(
        "Summary: rx_events=%d remote_audio_frames=%d rx_audio_rtp=%d(%dB) video_frames_sent=%d tx_video_rtp=%d clicked=%s cursor=(%d,%d) typed=%r",
        len(received_events),
        remote_audio_frames,
        rx_audio_pkts,
        rx_audio_bytes,
        video_track.frame_idx,
        tx_video_pkts,
        video_track.clicked,
        video_track.cursor_x,
        video_track.cursor_y,
        video_track.typed,
    )
    if event_file:
        event_file.close()
    await pc.close()


def main() -> None:
    parser = argparse.ArgumentParser(description="Probe Skydive WebRTC + SkydiveEvents/1 (direct or via HTTP/SOCKS5 proxy).")
    parser.add_argument("--proxy-host", default=DEFAULT_PROXY_HOST)
    parser.add_argument("--proxy-port", type=int, default=DEFAULT_PROXY_PORT)
    parser.add_argument("--no-proxy", action="store_true", help="Connect directly without an HTTP/SOCKS5 proxy")
    parser.add_argument("--token", help="ChatGPT OAuth access token (or SKYDIVE_TOKEN env)")
    parser.add_argument("--account-id", help="ChatGPT-Account-ID (or SKYDIVE_ACCOUNT_ID env)")
    parser.add_argument("--platform", default="windows", choices=["macos", "windows"])
    parser.add_argument("--reasoning-effort", default="high", choices=["xlow", "high", "3xhigh"])
    parser.add_argument("--sleep-mode", default="relative", choices=["relative", "elapsed_credit"])
    parser.add_argument("--command-extensions", default="confirm,hangup")
    parser.add_argument("--previews", default="label_text")
    parser.add_argument("--inspect", action="store_true")
    parser.add_argument("--frame-telemetry", action="store_true")
    parser.add_argument("--model", default=None)
    parser.add_argument("--dot-id", default=None)
    parser.add_argument("--use-primary-dot", action="store_true")
    parser.add_argument("--context", default=None)
    parser.add_argument("--extra-session-json", default=None)
    parser.add_argument("--width", type=int, default=1280)
    parser.add_argument("--height", type=int, default=720)
    parser.add_argument("--fps", type=int, default=2)
    parser.add_argument("--bitrate", type=int, default=1_200_000)
    parser.add_argument("--no-video", action="store_true")
    parser.add_argument("--send-silence-audio", action="store_true", help="Attach 48kHz stereo silent Opus track after session.created")
    parser.add_argument("--prompt", default=None, help="Send input.text.append after session.created")
    parser.add_argument("--pre-prompt-delay", type=float, default=1.5)
    parser.add_argument("--auto-ack", action="store_true", help="Auto-acknowledge computer.commands")
    parser.add_argument("--duration", type=float, default=12.0, help="Seconds to stay connected")
    parser.add_argument("--log-events", default=None, help="Write JSONL tx/rx event log to path")
    parser.add_argument("-v", "--verbose", action="store_true")
    args = parser.parse_args()

    logging.basicConfig(
        level=logging.DEBUG if args.verbose else logging.INFO,
        format="%(asctime)s %(levelname)s %(name)s: %(message)s",
    )
    if not args.verbose:
        logging.getLogger("aioice").setLevel(logging.WARNING)
        logging.getLogger("aiortc").setLevel(logging.WARNING)

    asyncio.run(run_probe(args))


if __name__ == "__main__":
    main()
