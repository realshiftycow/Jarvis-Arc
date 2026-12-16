#!/usr/bin/env python3
"""Flash Jarvis Arc (Waveshare ESP32-S3-Touch-LCD-1.85B) and provision private NVS secrets."""

import argparse
import base64
import csv
import hashlib
import ipaddress
import json
import os
import re
import ssl
import stat
import subprocess
import sys
import tempfile
from pathlib import Path


ROOT = Path(__file__).resolve().parent.parent
BUILD = ROOT / "build"
PARTITIONS = ROOT / "partitions.csv"
FLASHER_ARGS = BUILD / "flasher_args.json"
DEFAULT_CONFIG = ROOT / "secrets" / "provisioning.json"
DEFAULTS = {
    "wg_mask": "255.255.255.0",
    "wg_endpoint": "203.0.113.1",
    "wg_port": 51820,
    "control_host": "192.0.2.10",
    "control_port": 50101,
}
REQUIRED = (
    "wifi_ssid",
    "wifi_pass",
    "wg_private",
    "wg_peer",
    "wg_ip",
    "overtake_token",
)
NVS_NAMESPACE = "overtake"
BAUD = "460800"
MAX_CERT_PEM_BYTES = 2047
# Matches sdkconfig.defaults for the Waveshare 1.85B (IDF writes QIO builds as dio in the image header).
FALLBACK_WRITE_FLASH_ARGS = ("--flash_mode", "dio", "--flash_size", "16MB", "--flash_freq", "80m")


def fail(message):
    raise SystemExit(message)


def run(command, *, quiet=False):
    try:
        return subprocess.run(
            command,
            check=True,
            stdout=subprocess.DEVNULL if quiet else None,
            stderr=subprocess.PIPE if quiet else None,
        )
    except subprocess.CalledProcessError:
        fail(f"command failed: {Path(command[0]).name}")


def read_private_text(path, label, *, encoding="utf-8"):
    try:
        info = path.lstat()
    except FileNotFoundError:
        fail(f"{label} file not found: {path}")
    if stat.S_ISLNK(info.st_mode) or not stat.S_ISREG(info.st_mode):
        fail(f"{label} file must be a regular file, not a symlink: {path}")
    if info.st_mode & 0o077:
        fail(f"{label} file must be mode 600: chmod 600 {path}")
    try:
        return path.read_text(encoding=encoding)
    except (OSError, UnicodeError):
        fail(f"{label} file is not valid {encoding.upper()} text: {path}")


def read_private_pem(path, label="certificate"):
    pem = read_private_text(path, label, encoding="ascii").strip() + "\n"
    if len(pem.encode("ascii")) > MAX_CERT_PEM_BYTES:
        fail(f"{label} exceeds NVS limit ({MAX_CERT_PEM_BYTES} bytes): {path}")
    return pem


def read_private_json(path, label="configuration"):
    try:
        raw = json.loads(read_private_text(path, label))
    except json.JSONDecodeError:
        fail(f"{label} file is not valid JSON: {path}")
    if not isinstance(raw, dict):
        fail(f"{label} JSON must be an object: {path}")
    return raw


def load_config(path, *, wifi_path=None, voice_path=None):
    raw = read_private_json(path, "provisioning")
    config = DEFAULTS | raw

    if wifi_path is not None:
        wifi = read_private_json(wifi_path, "wifi")
        ssid = wifi.get("ssid", wifi.get("wifi_ssid"))
        password = wifi.get("password", wifi.get("wifi_pass"))
        if not ssid or not password:
            fail(f"wifi config must contain ssid and password: {wifi_path}")
        config["wifi_ssid"] = ssid
        config["wifi_pass"] = password

    if voice_path is not None:
        voice = read_private_json(voice_path, "voice bridge")
        config["voice_host"] = voice.get("host")
        config["voice_port"] = voice.get("port")
        config["voice_token"] = voice.get("bridgeToken")
        config["voice_cert_sha256"] = voice.get("bridgeCertSha256")
        cert_candidate = Path(voice["certPath"]) if voice.get("certPath") else voice_path.parent / "cert.pem"
        config["voice_cert_pem"] = read_private_pem(cert_candidate, "voice bridge certificate")

    missing = [key for key in REQUIRED if not config.get(key)]
    if missing:
        fail("missing provisioning fields: " + ", ".join(missing))
    validate_config(config)
    return config


def valid_wireguard_key(value, optional=False):
    if optional and not value:
        return True
    if not isinstance(value, str) or len(value) != 44 or not value.endswith("="):
        return False
    try:
        return len(base64.b64decode(value, validate=True)) == 32
    except (ValueError, base64.binascii.Error):
        return False


def valid_hex64(value):
    return isinstance(value, str) and bool(re.fullmatch(r"[0-9a-f]{64}", value))


def validate_config(config):
    string_limits = {
        "wifi_ssid": 32,
        "wifi_pass": 64,
    }
    for key, limit in string_limits.items():
        value = config.get(key)
        if not isinstance(value, str) or not value or len(value.encode("utf-8")) > limit:
            fail(f"invalid provisioning field: {key}")
    if len(config["wifi_pass"]) < 8:
        fail("wifi_pass must contain at least 8 characters")
    for key in ("wg_private", "wg_peer"):
        if not valid_wireguard_key(config.get(key)):
            fail(f"invalid provisioning field: {key}")
    if not valid_wireguard_key(config.get("wg_psk", ""), optional=True):
        fail("invalid provisioning field: wg_psk")
    if not valid_hex64(config.get("overtake_token")):
        fail("overtake_token must be 64 lowercase hexadecimal characters")
    # arc_ota.c peer-locks OTA to a numeric control_host; a hostname silently disables wireless OTA.
    for key in ("wg_ip", "wg_mask", "wg_endpoint", "control_host"):
        try:
            ipaddress.IPv4Address(config[key])
        except (ipaddress.AddressValueError, KeyError, TypeError):
            fail(f"invalid provisioning field: {key}")
    for key in ("wg_port", "control_port"):
        value = config.get(key)
        if type(value) is not int or not 1 <= value <= 65535:
            fail(f"invalid provisioning field: {key}")

    voice_keys = ("voice_host", "voice_port", "voice_token", "voice_cert_sha256", "voice_cert_pem")
    present_voice = [k for k in voice_keys if config.get(k) not in (None, "")]
    if present_voice:
        if len(present_voice) != len(voice_keys):
            fail("voice bridge provisioning requires all of: " + ", ".join(voice_keys))
        host = config["voice_host"]
        if not isinstance(host, str) or not host or len(host.encode("utf-8")) > 63:
            fail("invalid provisioning field: voice_host")
        port = config["voice_port"]
        if type(port) is not int or not 1 <= port <= 65535:
            fail("invalid provisioning field: voice_port")
        if not valid_hex64(config["voice_token"]):
            fail("voice_token must be 64 lowercase hexadecimal characters")
        if not valid_hex64(config["voice_cert_sha256"]):
            fail("voice_cert_sha256 must be 64 lowercase hexadecimal characters")
        pem = config["voice_cert_pem"]
        if not isinstance(pem, str) or "BEGIN CERTIFICATE" not in pem or len(pem.encode("ascii", "ignore")) > MAX_CERT_PEM_BYTES:
            fail("invalid provisioning field: voice_cert_pem")
        try:
            der = ssl.PEM_cert_to_DER_cert(pem)
        except ValueError:
            fail("voice_cert_pem is not a valid PEM X.509 certificate")
        if hashlib.sha256(der).hexdigest() != config["voice_cert_sha256"]:
            fail("voice_cert_pem SHA-256 does not match voice_cert_sha256")


def nvs_layout(partitions_path=PARTITIONS):
    for row in csv.reader(line for line in partitions_path.read_text().splitlines() if not line.startswith("#")):
        if row and row[0].strip() == "nvs":
            return row[3].strip(), row[4].strip()
    fail("nvs partition is missing from partitions.csv")


def build_nvs_entries(config):
    entries = [
        ("wifi_ssid", "string", config["wifi_ssid"]),
        ("wifi_pass", "string", config["wifi_pass"]),
        ("wg_private", "string", config["wg_private"]),
        ("wg_peer", "string", config["wg_peer"]),
        ("wg_psk", "string", config.get("wg_psk", "")),
        ("wg_ip", "string", config["wg_ip"]),
        ("wg_mask", "string", config["wg_mask"]),
        ("wg_endpoint", "string", config["wg_endpoint"]),
        ("wg_port", "u16", config["wg_port"]),
        ("control_host", "string", config["control_host"]),
        ("control_port", "u16", config["control_port"]),
        ("overtake_token", "string", config["overtake_token"]),
    ]
    if config.get("voice_host"):
        entries.extend([
            ("voice_host", "string", config["voice_host"]),
            ("voice_port", "u16", config["voice_port"]),
            ("voice_token", "string", config["voice_token"]),
            ("voice_cert_sha", "string", config["voice_cert_sha256"]),
            ("voice_cert_pem", "string", config["voice_cert_pem"]),
        ])
    return entries


def write_nvs_csv(config, csv_path, pem_path=None):
    entries = build_nvs_entries(config)
    descriptor = os.open(csv_path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(descriptor, "w", newline="", encoding="utf-8") as output:
        writer = csv.writer(output)
        writer.writerow(("key", "type", "encoding", "value"))
        writer.writerow((NVS_NAMESPACE, "namespace", "", ""))
        for key, encoding, value in entries:
            if key == "voice_cert_pem":
                if pem_path is None:
                    pem_path = csv_path.parent / "voice_cert.pem"
                pem_fd = os.open(pem_path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
                with os.fdopen(pem_fd, "w", encoding="ascii", newline="\n") as pem_out:
                    pem_out.write(value)
                writer.writerow((key, "file", "string", str(pem_path)))
            else:
                writer.writerow((key, "data", encoding, value))


def make_nvs(config, temporary):
    csv_path = temporary / "provisioning.csv"
    binary_path = temporary / "nvs.bin"
    write_nvs_csv(config, csv_path)
    _, size = nvs_layout()
    idf_path = os.environ.get("IDF_PATH")
    if not idf_path:
        fail("IDF_PATH is unset; source your ESP-IDF export.sh first")
    generator = Path(idf_path) / "components/nvs_flash/nvs_partition_generator/nvs_partition_gen.py"
    run([sys.executable, str(generator), "generate", str(csv_path), str(binary_path), size], quiet=True)
    binary_path.chmod(0o600)
    return binary_path


def firmware_files():
    if not FLASHER_ARGS.exists():
        fail("firmware is not built; run idf.py build first")
    args = json.loads(FLASHER_ARGS.read_text())
    return {offset: BUILD / relative for offset, relative in args["flash_files"].items()}


def write_flash_args(args_path=FLASHER_ARGS):
    if not args_path.exists():
        return list(FALLBACK_WRITE_FLASH_ARGS)
    return json.loads(args_path.read_text())["write_flash_args"]


def detect_port(requested):
    if requested:
        return requested
    ports = sorted(Path("/dev").glob("ttyACM*"))
    if len(ports) != 1:
        fail("could not select a unique /dev/ttyACM* device; pass --port")
    return str(ports[0])


def usb_ids(port):
    result = subprocess.run(
        ["udevadm", "info", "--query=property", "--name", port],
        capture_output=True,
        text=True,
    )
    if result.returncode != 0:
        return None, None
    properties = dict(
        line.split("=", 1) for line in result.stdout.splitlines() if "=" in line
    )
    return properties.get("ID_VENDOR_ID", "").lower(), properties.get("ID_MODEL_ID", "").lower()


def require_rom_downloader(port):
    vendor, product = usb_ids(port)
    if (vendor, product) == ("303a", "1001"):
        return port
    if (vendor, product) == ("303a", "4011"):
        fail("Jarvis Arc firmware is running; enter ROM download mode by holding BOOT while powering on or replugging USB-C")
    fail("selected serial device is not an ESP32-S3 ROM downloader (expected 303a:1001)")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--config", type=Path, default=DEFAULT_CONFIG)
    parser.add_argument("--wifi-config", type=Path, help="optional mode-600 JSON with ssid and password (overrides wifi_ssid/wifi_pass)")
    parser.add_argument("--voice-config", type=Path, help="optional mode-600 phone-bridge config.json for Phase 2 voice")
    parser.add_argument("--port", help="serial device; auto-detected when exactly one /dev/ttyACM* exists")
    parser.add_argument("--app-only", action="store_true", help="flash firmware app without changing provisioning")
    parser.add_argument("--provision-only", action="store_true", help="flash provisioning NVS without changing firmware")
    parser.add_argument("--erase", action="store_true", help="erase the full flash chip before flashing")
    parser.add_argument("--before", default="usb_reset", choices=("default_reset", "usb_reset", "no_reset"),
                        help="esptool --before reset mode (default: usb_reset)")
    parser.add_argument("--no-stub", action="store_true", help="disable esptool flasher stub (slower fallback)")
    options = parser.parse_args()
    if options.app_only and options.provision_only:
        fail("--app-only and --provision-only are mutually exclusive")
    if options.erase and (options.app_only or options.provision_only):
        fail("--erase requires a complete firmware and provisioning flash")

    port = require_rom_downloader(detect_port(options.port))
    write_args = write_flash_args()
    files = {} if options.provision_only else firmware_files()
    with tempfile.TemporaryDirectory(prefix="jarvis-arc-") as directory:
        temporary = Path(directory)
        if options.app_only:
            flasher = json.loads(FLASHER_ARGS.read_text())
            files = {flasher["app"]["offset"]: BUILD / flasher["app"]["file"]}
            for section in ("bootloader", "otadata"):
                if section in flasher:
                    files[flasher[section]["offset"]] = BUILD / flasher[section]["file"]
        else:
            config = load_config(
                options.config,
                wifi_path=options.wifi_config,
                voice_path=options.voice_config,
            )
            nvs_offset, _ = nvs_layout()
            files = files | {nvs_offset: make_nvs(config, temporary)}

        command = [
            sys.executable,
            "-m",
            "esptool",
            "--chip",
            "esp32s3",
            "--port",
            port,
            "--baud",
            BAUD,
            "--before",
            options.before,
        ]
        if options.no_stub:
            command.append("--no-stub")
        write_cmd = ["write_flash", *write_args]
        if options.erase:
            write_cmd.append("--erase-all")
        pairs = []
        for offset, path in sorted(files.items(), key=lambda item: int(item[0], 16)):
            pairs.extend((offset, str(path)))
        run(command + write_cmd + pairs)
    print("Jarvis Arc flash completed; temporary provisioning artifacts were removed.")


if __name__ == "__main__":
    main()
