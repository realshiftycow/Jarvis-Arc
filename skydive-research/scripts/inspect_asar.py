#!/usr/bin/env python3
"""Search ChatGPT.app's Electron app.asar archive for Skydive references."""

from __future__ import annotations

import argparse
import json
import re
import struct


def walk_asar(node: dict, prefix: str = ""):
    if "files" in node:
        for name, child in node["files"].items():
            yield from walk_asar(child, f"{prefix}/{name}" if prefix else name)
    elif "offset" in node:
        yield prefix, int(node["offset"]), int(node["size"])


def main() -> None:
    parser = argparse.ArgumentParser(description="Search app.asar for a regex pattern.")
    parser.add_argument("pattern", nargs="?", default="skydive", help="Regex pattern (default: skydive)")
    parser.add_argument("--asar", default="binaries/app.asar", help="Path to app.asar")
    parser.add_argument("--context", type=int, default=160, help="Character context around matches")
    parser.add_argument("--limit", type=int, default=20, help="Max snippets per file")
    args = parser.parse_args()

    rx = re.compile(args.pattern, re.IGNORECASE)
    with open(args.asar, "rb") as f:
        _, payload_len, _, json_len = struct.unpack("<IIII", f.read(16))
        header = json.loads(f.read(json_len).decode("utf-8"))
        base_offset = 8 + payload_len

        for name, off, sz in walk_asar(header):
            if not name.endswith((".js", ".cjs", ".mjs", ".json")):
                continue
            f.seek(base_offset + off)
            text = f.read(sz).decode("utf-8", errors="replace")
            matches = list(rx.finditer(text))
            if not matches:
                continue
            print(f"\n=== {name} ({sz} bytes, {len(matches)} matches) ===")
            for m in matches[: args.limit]:
                s = max(0, m.start() - args.context)
                e = min(len(text), m.end() + args.context)
                print("  ", text[s:e].replace("\n", " "))


if __name__ == "__main__":
    main()
