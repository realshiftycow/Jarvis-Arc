import base64
import contextlib
import csv
import hashlib
import importlib.util
import io
import json
import os
import tempfile
import unittest
from pathlib import Path
from unittest import mock


ROOT = Path(__file__).resolve().parent.parent


def load_tool(name):
    spec = importlib.util.spec_from_file_location(name, ROOT / "tools" / f"{name}.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


PROVISION = load_tool("provision")
OTA = load_tool("ota")

VALID_KEY = "A" * 43 + "="
VALID_HEX64 = "0123456789abcdef" * 4
FAKE_DER = b"\x30\x06\x02\x01\x01\x02\x01\x02"
FAKE_PEM = (
    "-----BEGIN CERTIFICATE-----\n"
    + base64.b64encode(FAKE_DER).decode("ascii")
    + "\n-----END CERTIFICATE-----\n"
)
FAKE_SHA256 = hashlib.sha256(FAKE_DER).hexdigest()


def write_secret_json(path: Path, data: dict, mode: int = 0o600) -> Path:
    path.write_text(json.dumps(data), encoding="utf-8")
    os.chmod(path, mode)
    return path


class ProvisionTests(unittest.TestCase):
    def base_config(self):
        return {
            "wifi_ssid": "ExampleHotspot",
            "wifi_pass": "supersecret123",
            "wg_private": VALID_KEY,
            "wg_peer": VALID_KEY,
            "wg_ip": "198.51.100.8",
            "overtake_token": VALID_HEX64,
        }

    def test_loads_and_overrides_wifi_and_voice(self):
        with tempfile.TemporaryDirectory() as tmp:
            base = write_secret_json(Path(tmp) / "prov.json", self.base_config())
            wifi = write_secret_json(Path(tmp) / "wifi.json", {"ssid": "NewHotspot", "password": "freshpassword99"})
            cert_path = Path(tmp) / "cert.pem"
            cert_path.write_text(FAKE_PEM, encoding="ascii")
            os.chmod(cert_path, 0o600)
            voice = write_secret_json(
                Path(tmp) / "voice.json",
                {
                    "host": "192.0.2.10",
                    "port": 8443,
                    "bridgeToken": "f" * 64,
                    "bridgeCertSha256": FAKE_SHA256,
                    "certPath": str(cert_path),
                },
            )
            cfg = PROVISION.load_config(base, wifi_path=wifi, voice_path=voice)
            self.assertEqual(cfg["wifi_ssid"], "NewHotspot")
            self.assertEqual(cfg["wifi_pass"], "freshpassword99")
            self.assertEqual(cfg["voice_host"], "192.0.2.10")
            self.assertEqual(cfg["voice_port"], 8443)
            self.assertEqual(cfg["voice_cert_pem"], FAKE_PEM)

            csv_path = Path(tmp) / "out.csv"
            PROVISION.write_nvs_csv(cfg, csv_path)
            self.assertEqual(csv_path.stat().st_mode & 0o777, 0o600)
            rows = list(csv.reader(csv_path.read_text(encoding="utf-8").splitlines()))
            by_key = {row[0]: row for row in rows[2:]}
            self.assertEqual(by_key["wifi_ssid"][3], "NewHotspot")
            self.assertEqual(by_key["voice_cert_sha"][3], FAKE_SHA256)
            self.assertEqual(by_key["voice_cert_pem"][1], "file")
            self.assertEqual(by_key["voice_cert_pem"][2], "string")
            pem_file = Path(by_key["voice_cert_pem"][3])
            self.assertEqual(pem_file.stat().st_mode & 0o777, 0o600)
            self.assertEqual(pem_file.read_text(encoding="ascii"), FAKE_PEM)

    def test_rejects_mismatched_cert_sha(self):
        cfg = PROVISION.DEFAULTS | self.base_config() | {
            "voice_host": "192.0.2.10",
            "voice_port": 8443,
            "voice_token": "f" * 64,
            "voice_cert_sha256": "b" * 64,
            "voice_cert_pem": FAKE_PEM,
        }
        with self.assertRaises(SystemExit):
            PROVISION.validate_config(cfg)

    def test_rejects_world_readable_secrets(self):
        with tempfile.TemporaryDirectory() as tmp:
            bad = write_secret_json(Path(tmp) / "prov.json", self.base_config(), mode=0o644)
            with self.assertRaises(SystemExit):
                PROVISION.load_config(bad)

    def test_rejects_partial_voice_config(self):
        cfg = PROVISION.DEFAULTS | self.base_config() | {"voice_host": "192.0.2.10"}
        with self.assertRaises(SystemExit):
            PROVISION.validate_config(cfg)

    def test_rejects_boolean_port(self):
        cfg = PROVISION.DEFAULTS | self.base_config() | {"wg_port": True}
        with self.assertRaises(SystemExit):
            PROVISION.validate_config(cfg)

    def test_rejects_hostname_control_host(self):
        cfg = PROVISION.DEFAULTS | self.base_config() | {"control_host": "controller.local"}
        with self.assertRaises(SystemExit):
            PROVISION.validate_config(cfg)

    def test_write_flash_args_fallback_without_build(self):
        with tempfile.TemporaryDirectory() as tmp:
            args = PROVISION.write_flash_args(Path(tmp) / "flasher_args.json")
        self.assertEqual(args, list(PROVISION.FALLBACK_WRITE_FLASH_ARGS))

    def test_reads_nvs_layout(self):
        offset, size = PROVISION.nvs_layout()
        self.assertEqual(offset, "0x9000")
        self.assertEqual(size, "0x8000")


class OtaTests(unittest.TestCase):
    def wait_with_health(self, partition, **kwargs):
        health = (200, {"partition": partition, "uptime_s": 5})
        with mock.patch.object(OTA, "get_health", return_value=health), \
                mock.patch.object(OTA.time, "sleep"), \
                contextlib.redirect_stdout(io.StringIO()):
            OTA.wait_for_reboot("198.51.100.8", 8080, VALID_HEX64, **kwargs)

    def test_detects_rollback(self):
        with self.assertRaises(SystemExit) as raised:
            self.wait_with_health("ota_0", old_partition="ota_0", target_partition="ota_1")
        self.assertIn("rolled back", str(raised.exception))

    def test_accepts_target_partition(self):
        self.wait_with_health("ota_1", old_partition="ota_0", target_partition="ota_1")

    def test_timeout_fails_nonzero(self):
        with mock.patch.object(OTA, "get_health", side_effect=OSError("unreachable")), \
                mock.patch.object(OTA.time, "sleep"), \
                contextlib.redirect_stdout(io.StringIO()), \
                self.assertRaises(SystemExit) as raised:
            OTA.wait_for_reboot("198.51.100.8", 8080, VALID_HEX64, timeout_s=0.0)
        self.assertIn("timeout", str(raised.exception))

    def test_load_provisioning_rejects_world_readable(self):
        with tempfile.TemporaryDirectory() as tmp:
            bad = write_secret_json(Path(tmp) / "prov.json", {"wg_ip": "198.51.100.8", "overtake_token": VALID_HEX64}, 0o644)
            with self.assertRaises(SystemExit):
                OTA.load_provisioning(bad)


if __name__ == "__main__":
    unittest.main()
