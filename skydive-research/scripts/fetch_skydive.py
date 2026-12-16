#!/usr/bin/env python3
"""Fetch OpenAI's macOS ChatGPT Sparkle appcast and range-extract Skydive binaries.

Uses HTTP Range requests over curl so only Skydive.app and app.asar (~16 MB) are
downloaded instead of the full ~718 MB ChatGPT-darwin-arm64 zip archive.
"""

from __future__ import annotations

import argparse
import io
import os
from pathlib import Path
import subprocess
import xml.etree.ElementTree as ET
import zipfile

APPCAST_URL = "https://persistent.oaistatic.com/codex-app-prod/appcast.xml"
SPARKLE_NS = {"sparkle": "http://www.andymatuschak.org/xml-namespaces/sparkle"}

DEFAULT_TARGETS = {
    "ChatGPT.app/Contents/Resources/Skydive.app/Contents/MacOS/Skydive": "Skydive",
    "ChatGPT.app/Contents/Resources/Skydive.app/Contents/Info.plist": "Skydive-Info.plist",
    "ChatGPT.app/Contents/Resources/Skydive.app/Contents/SharedSupport/SkydiveHelper.app/Contents/MacOS/SkydiveHelper": "SkydiveHelper",
    "ChatGPT.app/Contents/Resources/app.asar": "app.asar",
    "ChatGPT.app/Contents/Info.plist": "ChatGPT-Info.plist",
}


class RemoteZipFile(io.RawIOBase):
    """Seekable read-only file backed by HTTP Range requests via curl."""

    def __init__(self, url: str) -> None:
        self.url = url
        hdr = subprocess.check_output(["curl", "-sSI", url]).decode("utf-8", errors="replace")
        size = None
        for line in hdr.splitlines():
            if line.lower().startswith("content-length:"):
                size = int(line.split(":", 1)[1].strip())
                break
        if size is None:
            raise RuntimeError(f"Missing Content-Length header for {url}")
        self.size = size
        self.pos = 0

    def readable(self) -> bool:
        return True

    def seekable(self) -> bool:
        return True

    def tell(self) -> int:
        return self.pos

    def seek(self, offset: int, whence: int = io.SEEK_SET) -> int:
        if whence == io.SEEK_SET:
            self.pos = offset
        elif whence == io.SEEK_CUR:
            self.pos += offset
        elif whence == io.SEEK_END:
            self.pos = self.size + offset
        else:
            raise ValueError(f"Unsupported whence: {whence}")
        return self.pos

    def read(self, n: int = -1) -> bytes:
        if n == 0 or self.pos >= self.size:
            return b""
        end = self.size - 1 if n < 0 else min(self.size - 1, self.pos + n - 1)
        data = subprocess.check_output(["curl", "-sS", "-r", f"{self.pos}-{end}", self.url])
        self.pos += len(data)
        return data


def fetch_latest_zip_url(appcast_out: str) -> tuple[str, str]:
    xml_bytes = subprocess.check_output(["curl", "-sSL", APPCAST_URL])
    with open(appcast_out, "wb") as f:
        f.write(xml_bytes)
    root = ET.fromstring(xml_bytes)
    item = root.find("./channel/item")
    if item is None:
        raise RuntimeError("No <item> entries found in appcast.xml")
    version = item.findtext("sparkle:shortVersionString", default="unknown", namespaces=SPARKLE_NS)
    enclosure = item.find("enclosure")
    if enclosure is None or not enclosure.attrib.get("url"):
        raise RuntimeError("Missing <enclosure url=...> in latest appcast item")
    return version, enclosure.attrib["url"]


def main() -> None:
    default_out = str(Path(__file__).resolve().parent.parent / "binaries")
    parser = argparse.ArgumentParser(description="Extract Skydive binaries from OpenAI's macOS ChatGPT zip.")
    parser.add_argument("--out", default=default_out, help="Output directory (default: skydive-research/binaries)")
    parser.add_argument("--url", help="Explicit ChatGPT-darwin-arm64-*.zip URL (skips appcast lookup)")
    parser.add_argument("--list", action="store_true", help="List Skydive.app entries without extracting")
    args = parser.parse_args()

    os.makedirs(args.out, exist_ok=True)
    if args.url:
        zip_url = args.url
        print(f"Using zip URL: {zip_url}")
    else:
        appcast_path = os.path.join(args.out, "appcast.xml")
        version, zip_url = fetch_latest_zip_url(appcast_path)
        print(f"Latest appcast version: {version} -> {zip_url}")

    with zipfile.ZipFile(RemoteZipFile(zip_url)) as zf:
        if args.list:
            for info in zf.infolist():
                if "Skydive.app/" in info.filename or info.filename.endswith("app.asar"):
                    print(f"{info.compress_size:10d}  {info.file_size:10d}  {info.filename}")
            return

        for src, dst_name in DEFAULT_TARGETS.items():
            dest = os.path.join(args.out, dst_name)
            blob = zf.read(src)
            with open(dest, "wb") as f:
                f.write(blob)
            print(f"Extracted {len(blob):10d} bytes -> {dest}")


if __name__ == "__main__":
    main()
