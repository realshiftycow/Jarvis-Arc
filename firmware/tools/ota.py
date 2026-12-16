#!/usr/bin/env python3
"""Push a built Jarvis Arc firmware image wirelessly over WireGuard OTA."""

import argparse
import hashlib
import http.client
import json
import sys
import time
from pathlib import Path

TOOLS = str(Path(__file__).resolve().parent)
if TOOLS not in sys.path:
    sys.path.insert(0, TOOLS)
from provision import BUILD, DEFAULT_CONFIG, read_private_json  # noqa: E402


DEFAULT_BIN = BUILD / "jarvis_arc.bin"
DEFAULT_PORT = 8080
CHUNK_SIZE = 16384


def fail(msg):
    raise SystemExit(f"error: {msg}")


def load_provisioning(path: Path) -> dict:
    data = read_private_json(path, "provisioning")
    if not data.get("wg_ip") or not data.get("overtake_token"):
        fail("provisioning config must contain wg_ip and overtake_token")
    return data


def get_health(host: str, port: int, token: str, timeout: float = 5.0):
    conn = http.client.HTTPConnection(host, port, timeout=timeout)
    try:
        conn.request("GET", "/health", headers={"X-Arc-Token": token})
        resp = conn.getresponse()
        body = resp.read().decode("utf-8", errors="replace")
        return resp.status, json.loads(body) if body.startswith("{") else {"raw": body}
    finally:
        conn.close()


def get_logs(host: str, port: int, token: str, timeout: float = 5.0):
    conn = http.client.HTTPConnection(host, port, timeout=timeout)
    try:
        conn.request("GET", "/logs", headers={"X-Arc-Token": token})
        resp = conn.getresponse()
        body = resp.read().decode("utf-8", errors="replace")
        return resp.status, body
    finally:
        conn.close()


def push_ota(host: str, port: int, token: str, image_path: Path):
    if not image_path.is_file():
        fail(f"firmware binary not found: {image_path} (run idf.py build first)")
    data = image_path.read_bytes()
    if len(data) < 4096 or data[0] != 0xE9:
        fail(f"not a valid ESP32-S3 firmware image: {image_path}")
    sha256 = hashlib.sha256(data).hexdigest()

    print(f"Checking badge at {host}:{port} ...")
    try:
        status, info = get_health(host, port, token, timeout=6.0)
    except OSError as exc:
        fail(f"cannot reach {host}:{port} ({exc}) - verify badge WG is UP and your WireGuard router allows tcp/{port}")
    if status != 200:
        fail(f"health check returned HTTP {status}: {info}")
    print(
        f"Online: v{info.get('version')} on {info.get('partition')} "
        f"(up {info.get('uptime_s')}s, free int {info.get('free_int_kb')} KB)"
    )
    if info.get("busy"):
        fail("badge reports busy (active voice call or paired overtake procedure session); end it before OTA")
    old_partition = info.get("partition")

    print(f"Uploading {image_path.name} ({len(data):,} bytes, sha256={sha256[:12]}...)")
    conn = http.client.HTTPConnection(host, port, timeout=30.0)
    t0 = time.monotonic()
    try:
        conn.putrequest("POST", "/ota")
        conn.putheader("Content-Type", "application/octet-stream")
        conn.putheader("Content-Length", str(len(data)))
        conn.putheader("X-Arc-Token", token)
        conn.putheader("X-Arc-Sha256", sha256)
        conn.endheaders()

        sent = 0
        total = len(data)
        while sent < total:
            chunk = data[sent : sent + CHUNK_SIZE]
            conn.send(chunk)
            sent += len(chunk)
            pct = (sent * 100) // total
            bars = pct // 4
            elapsed = max(0.01, time.monotonic() - t0)
            kbps = (sent / 1024.0) / elapsed
            sys.stdout.write(f"\r  [{'#' * bars}{'-' * (25 - bars)}] {pct:3d}% ({kbps:5.1f} KB/s)")
            sys.stdout.flush()
        sys.stdout.write("\n")
        sys.stdout.flush()

        resp = conn.getresponse()
        body = resp.read().decode("utf-8", errors="replace")
        if resp.status != 200:
            fail(f"OTA rejected (HTTP {resp.status}): {body}")
        elapsed = time.monotonic() - t0
        result = json.loads(body) if body.startswith("{") else {"raw": body}
        target_partition = result.get("partition")
        print(f"Verified & flashed in {elapsed:.1f}s -> rebooting into {target_partition or 'next slot'}")
    finally:
        conn.close()
    return old_partition, target_partition


def wait_for_reboot(host: str, port: int, token: str, old_partition=None, target_partition=None,
                    timeout_s: float = 45.0):
    print("Waiting for badge to reboot and rejoin WireGuard ...")
    time.sleep(3.0)
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        try:
            status, info = get_health(host, port, token, timeout=3.0)
            if status == 200 and info.get("uptime_s", 999) < 30:
                new_part = info.get("partition")
                print(
                    f"Back online: v{info.get('version')} on {new_part} "
                    f"(up {info.get('uptime_s')}s, free int {info.get('free_int_kb')} KB)"
                )
                if (target_partition and new_part != target_partition) or (
                    old_partition and new_part == old_partition
                ):
                    fail(
                        f"OTA rolled back: badge is running {new_part} instead of {target_partition or 'the new slot'}; "
                        "the new image reset before confirming itself"
                    )
                return
        except OSError:
            pass
        time.sleep(1.5)
    fail("badge did not respond within timeout (check screen for Wi-Fi/WG sync; power-cycle to roll back)")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin", type=Path, default=DEFAULT_BIN, help="firmware .bin to push")
    parser.add_argument("--config", type=Path, default=DEFAULT_CONFIG, help="mode-600 provisioning.json")
    parser.add_argument("--host", help="override target IP (default: wg_ip from provisioning.json)")
    parser.add_argument("--port", type=int, default=DEFAULT_PORT, help="OTA TCP port (default: 8080)")
    parser.add_argument("--health", action="store_true", help="only query /health without flashing")
    parser.add_argument("--logs", action="store_true", help="fetch live ESP_LOG ring buffer from /logs")
    parser.add_argument("--no-wait", action="store_true", help="do not wait for post-reboot health check")
    args = parser.parse_args()

    prov = load_provisioning(args.config)
    host = args.host or prov["wg_ip"]
    token = prov["overtake_token"]

    if args.logs:
        status, text = get_logs(host, args.port, token, timeout=6.0)
        if status != 200:
            fail(f"logs returned HTTP {status}: {text}")
        sys.stdout.write(text)
        if text and not text.endswith("\n"):
            sys.stdout.write("\n")
        return

    if args.health:
        status, info = get_health(host, args.port, token, timeout=6.0)
        print(f"HTTP {status}: {json.dumps(info)}")
        if status != 200:
            raise SystemExit(1)
        return

    old_partition, target_partition = push_ota(host, args.port, token, args.bin)
    if not args.no_wait:
        wait_for_reboot(host, args.port, token, old_partition, target_partition)


if __name__ == "__main__":
    main()
