#!/usr/bin/env python3
"""Static Mach-O arm64 analyzer for OpenAI's Skydive macOS binary.

Supports:
  - Listing Mach-O sections and endpoint cstrings
  - Finding ADRP+ADD xrefs to specific strings or virtual addresses
  - Finding all URLRequest HTTP header/method call sites
  - Disassembling address ranges with decoded cstrings and Swift inline small strings
  - Searching Swift reflection strings (__TEXT,__swift5_reflstr)
"""

from __future__ import annotations

import argparse
import re
import struct
import subprocess
from dataclasses import dataclass

MASK64 = (1 << 64) - 1
DEFAULT_BINARY = "binaries/Skydive"


@dataclass
class Section:
    addr: int
    size: int
    foff: int


class MachOBinary:
    def __init__(self, path: str) -> None:
        self.path = path
        with open(path, "rb") as f:
            self.data = f.read()
        self.sections = self._parse_sections()
        self._indirect_stubs: dict[int, str] | None = None

    def _parse_sections(self) -> dict[str, Section]:
        magic, _, _, _, ncmds = struct.unpack_from("<IIIII", self.data, 0)
        if magic != 0xFEEDFACF:
            raise ValueError(f"Expected 64-bit Mach-O (0xfeedfacf), got {hex(magic)}")
        off = 32
        sections: dict[str, Section] = {}
        for _ in range(ncmds):
            cmd, cmdsize = struct.unpack_from("<II", self.data, off)
            if cmd == 0x19:  # LC_SEGMENT_64
                segname = self.data[off + 8 : off + 24].split(b"\0", 1)[0].decode()
                nsects = struct.unpack_from("<I", self.data, off + 64)[0]
                soff = off + 72
                for _ in range(nsects):
                    sectname, _, addr, size, foff = struct.unpack_from("<16s16sQQI", self.data, soff)
                    sn = sectname.split(b"\0", 1)[0].decode()
                    sections[f"{segname},{sn}"] = Section(addr=addr, size=size, foff=foff)
                    soff += 80
            off += cmdsize
        return sections

    def iter_cstrings(self):
        sec = self.sections["__TEXT,__cstring"]
        blob = self.data[sec.foff : sec.foff + sec.size]
        pos = 0
        while pos < len(blob):
            end = blob.find(b"\0", pos)
            if end == -1:
                break
            if end > pos:
                yield sec.addr + pos, blob[pos:end].decode("utf-8", errors="replace")
            pos = end + 1

    def get_cstr(self, va: int) -> str | None:
        sec = self.sections["__TEXT,__cstring"]
        if sec.addr <= va < sec.addr + sec.size:
            idx = sec.foff + (va - sec.addr)
            end = self.data.find(b"\0", idx)
            if end != -1 and end - idx < 400:
                return self.data[idx:end].decode("utf-8", errors="replace")
        return None

    def indirect_stubs(self) -> dict[int, str]:
        if self._indirect_stubs is None:
            out = subprocess.check_output(["llvm-objdump", "--macho", "--indirect-symbols", self.path]).decode()
            stubs: dict[int, str] = {}
            for line in out.splitlines():
                m = re.match(r"\s*0x([0-9a-f]+)\s+\d+\s+(\S+)", line)
                if m:
                    stubs[int(m.group(1), 16)] = m.group(2)
            self._indirect_stubs = stubs
        return self._indirect_stubs

    def find_adrp_add_xrefs(self, target_vas: dict[int, str]) -> dict[str, list[int]]:
        text = self.sections["__TEXT,__text"]
        words = struct.unpack_from(f"<{text.size // 4}I", self.data, text.foff)
        target_pages = {va & ~0xFFF for va in target_vas}
        xrefs: dict[str, list[int]] = {}
        for i in range(len(words) - 1):
            w = words[i]
            if (w & 0x9F000000) != 0x90000000:
                continue
            imm = (((w >> 5) & 0x7FFFF) << 2) | ((w >> 29) & 3)
            if imm & (1 << 20):
                imm -= 1 << 21
            pc = text.addr + i * 4
            page = (pc & ~0xFFF) + (imm << 12)
            if page not in target_pages:
                continue
            rd = w & 0x1F
            for j in range(1, 5):
                if i + j >= len(words):
                    break
                w2 = words[i + j]
                if (w2 & 0xFFC00000) == 0x91000000 and ((w2 >> 5) & 0x1F) == rd:
                    va = page + ((w2 >> 10) & 0xFFF)
                    if va in target_vas:
                        xrefs.setdefault(target_vas[va], []).append(pc)
                        break
        return xrefs

    def find_bl_callers(self, target_vas: dict[int, str]) -> dict[str, list[int]]:
        text = self.sections["__TEXT,__text"]
        words = struct.unpack_from(f"<{text.size // 4}I", self.data, text.foff)
        hits: dict[str, list[int]] = {}
        for i, w in enumerate(words):
            if (w & 0xFC000000) == 0x94000000:
                imm26 = w & 0x3FFFFFF
                if imm26 & (1 << 25):
                    imm26 -= 1 << 26
                pc = text.addr + i * 4
                tgt = pc + (imm26 << 2)
                if tgt in target_vas:
                    hits.setdefault(target_vas[tgt], []).append(pc)
        return hits

    def decode_region(self, start: int, end: int) -> list[str]:
        out = subprocess.check_output(
            ["llvm-objdump", "-d", f"--start-address={hex(start)}", f"--stop-address={hex(end)}", self.path]
        ).decode("utf-8", errors="replace")
        stubs = self.indirect_stubs()
        regs: dict[str, int] = {}
        recent: list[str] = []

        def touch(reg: str) -> None:
            if reg in recent:
                recent.remove(reg)
            recent.append(reg)

        lines: list[str] = []
        for raw_line in out.splitlines():
            m = re.match(r"\s*([0-9a-f]+):\s+[0-9a-f]+\s+(\S+)\s*(.*)", raw_line)
            if not m:
                continue
            pc, op, args = int(m.group(1), 16), m.group(2), m.group(3)
            notes: list[str] = []

            if op == "adrp":
                am = re.match(r"(x\d+),\s*0x([0-9a-f]+)", args)
                if am:
                    regs[am.group(1)] = int(am.group(2), 16) & MASK64
            elif op == "add":
                am = re.match(r"(x\d+),\s*(x\d+),\s*#0x([0-9a-f]+)", args)
                if am and am.group(2) in regs:
                    va = (regs[am.group(2)] + int(am.group(3), 16)) & MASK64
                    regs[am.group(1)] = va
                    s = self.get_cstr(va)
                    if s:
                        notes.append(f'CSTR "{s}"')
            elif op in ("mov", "movk"):
                am = re.match(r"([xw]\d+),\s*#(-?0x[0-9a-f]+)(?:,\s*lsl\s*#(\d+))?", args)
                if am:
                    reg = "x" + am.group(1)[1:]
                    val = int(am.group(2), 16) & MASK64
                    if op == "mov":
                        regs[reg] = val
                    else:
                        shift = int(am.group(3))
                        regs[reg] = ((regs.get(reg, 0) & ~(0xFFFF << shift)) | (val << shift)) & MASK64
                    touch(reg)
                    v = regs[reg] & MASK64
                    top = (v >> 56) & 0xFF
                    if 0xE0 <= top <= 0xEF:
                        ln = top & 0x0F
                        for cand in reversed(recent):
                            if cand != reg and cand in regs:
                                raw = struct.pack("<QQ", regs[cand] & MASK64, v)[:ln]
                                if ln > 0 and all(0x20 <= b < 0x7F or b in (9, 10, 13) for b in raw):
                                    notes.append(f'SSTR "{raw.decode("ascii")}"')
                                    break
                elif op == "mov":
                    am2 = re.match(r"(x\d+),\s*(x\d+)", args)
                    if am2 and am2.group(2) in regs:
                        regs[am2.group(1)] = regs[am2.group(2)]
                        touch(am2.group(1))
            elif op == "bl":
                am = re.match(r"0x([0-9a-f]+)", args)
                if am:
                    tgt = int(am.group(1), 16)
                    if tgt in stubs and any(
                        k in stubs[tgt]
                        for k in ("URLRequest", "URL", "HTTP", "Session", "setValue", "addValue", "Cookie")
                    ):
                        notes.append(f"STUB {stubs[tgt]}")

            if notes:
                lines.append(f"{hex(pc)}: {' | '.join(notes)}")
        return lines


def cmd_endpoints(bin_obj: MachOBinary) -> None:
    keys = ("http://", "https://", "https+skydive", "/realtime", "/wham", "/tbo/", "chatgpt.com", "openai.com")
    for va, s in bin_obj.iter_cstrings():
        if any(k in s.lower() for k in keys) and not s.startswith(("/System/", "/usr/")):
            print(f"{hex(va)}: {s!r}")


def cmd_xrefs(bin_obj: MachOBinary, pattern: str) -> None:
    rx = re.compile(pattern, re.IGNORECASE)
    targets = {va: s for va, s in bin_obj.iter_cstrings() if rx.search(s)}
    print(f"Matched {len(targets)} cstrings; scanning __TEXT,__text for ADRP+ADD xrefs...")
    xrefs = bin_obj.find_adrp_add_xrefs(targets)
    for s, pcs in sorted(xrefs.items()):
        print(f"  {s!r}: {[hex(p) for p in pcs]}")


def cmd_http_calls(bin_obj: MachOBinary) -> None:
    stubs = bin_obj.indirect_stubs()
    wanted = {
        va: name
        for va, name in stubs.items()
        if any(
            k in name
            for k in (
                "URLRequestV8setValue",
                "URLRequestV8addValue",
                "URLRequestV10httpMethod",
                "URLRequestV23httpShouldHandleCookies",
            )
        )
        and va < 0x100F00000
    }
    hits = bin_obj.find_bl_callers(wanted)
    for name, pcs in sorted(hits.items()):
        print(f"{name} ({len(pcs)} calls):")
        for pc in pcs:
            print(f"  {hex(pc)}")


def cmd_refl(bin_obj: MachOBinary, needle: str, radius: int) -> None:
    sec = bin_obj.sections["__TEXT,__swift5_reflstr"]
    blob = bin_obj.data[sec.foff : sec.foff + sec.size]
    for m in re.finditer(re.escape(needle.encode()), blob):
        s = max(0, m.start() - radius)
        e = min(len(blob), m.end() + radius)
        parts = [p.decode("utf-8", errors="replace") for p in blob[s:e].split(b"\0") if p]
        print(f"+{hex(m.start())}: " + " | ".join(parts))


def main() -> None:
    parser = argparse.ArgumentParser(description="Inspect the Skydive macOS Mach-O arm64 binary.")
    parser.add_argument("--binary", default=DEFAULT_BINARY, help=f"Path to Mach-O binary (default: {DEFAULT_BINARY})")
    sub = parser.add_subparsers(dest="cmd", required=True)

    sub.add_parser("endpoints", help="List URL and endpoint cstrings")

    p_xref = sub.add_parser("xrefs", help="Find ADRP+ADD xrefs for cstrings matching a regex")
    p_xref.add_argument("pattern", help="Regex pattern to match against __TEXT,__cstring")

    sub.add_parser("http-calls", help="List URLRequest header/method/cookie call sites")

    p_dis = sub.add_parser("decode", help="Disassemble an address range with decoded cstrings & Swift inline strings")
    p_dis.add_argument("start", help="Start VA (hex, e.g. 0x10029ee00)")
    p_dis.add_argument("end", help="End VA (hex, e.g. 0x10029fc60)")

    p_refl = sub.add_parser("refl", help="Search __TEXT,__swift5_reflstr around a field name")
    p_refl.add_argument("needle", help="Substring to search for")
    p_refl.add_argument("--radius", type=int, default=250, help="Byte context radius (default: 250)")

    args = parser.parse_args()
    bin_obj = MachOBinary(args.binary)

    if args.cmd == "endpoints":
        cmd_endpoints(bin_obj)
    elif args.cmd == "xrefs":
        cmd_xrefs(bin_obj, args.pattern)
    elif args.cmd == "http-calls":
        cmd_http_calls(bin_obj)
    elif args.cmd == "decode":
        for line in bin_obj.decode_region(int(args.start, 16), int(args.end, 16)):
            print(line)
    elif args.cmd == "refl":
        cmd_refl(bin_obj, args.needle, args.radius)


if __name__ == "__main__":
    main()
