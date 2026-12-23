#!/usr/bin/env python3
"""Attribute Dynarmic A32 tick debits to the guest ELF and melonDS JIT arenas."""
import argparse
import csv
import json
import re
import subprocess
from collections import Counter
from pathlib import Path

from arm_profile import read


def symbol(site):
    name = site["FunctionName"].replace("(anonymous namespace)::", "")
    file = Path(site["FileName"]).name
    name = name.split("(", 1)[0] if not "<(" in name else name.split("<(", 1)[0]
    if file.startswith("rec"):
        group = "Recompiler runtime"
    elif file.startswith(("ARM", "CP15")):
        group = "DS core and interpreter"
    elif file.startswith(("GPU3D_Soft", "raster", "scene")):
        group = "3D rasterization"
    elif file.startswith("GPU3D"):
        group = "3D geometry"
    elif file.startswith(("GPU", "compose", "display")):
        group = "2D and presentation"
    elif file.startswith(("NDS.", "DMA.")):
        group = "NDS scheduling and IO"
    elif file.startswith(("SPU", "audio")):
        group = "Audio"
    else:
        group = "Other"
    return group, file, name


def locations(arm, histogram, start, end, pid=None):
    processes = set()
    bounds = {start - 1: {}, end: {}}
    for row in read(arm):
        if pid is not None and row["pid"] != pid or row["frame"] not in bounds:
            continue
        processes.add((row["pid"], row["code_base"], row["code_size"]))
        threads = bounds[row["frame"]]
        if row["tid"] in threads:
            raise ValueError("duplicate frame marker, select a single run")
        threads[row["tid"]] = row["slots"]
    if len(processes) != 1:
        raise ValueError("missing process or ambiguous PID")
    (pid, base, size), = processes
    before, after = bounds.values()
    if not before or not before.keys() <= after.keys():
        raise ValueError("missing marker or missing thread counters")
    slots = sum(after.values()) - sum(before.values())
    pcs, controls = Counter(), []
    hits = failed = thumb = 0
    for r in read(histogram):
        if r["pid"] != pid or r["start"] != start or r["end"] != end:
            continue
        n, ticks, pc = r["hits"], r["ticks"], r["pc"]
        if not ticks:
            controls.append(n)
            continue
        if n <= 0 or ticks < 0 or ticks > 65536 or pc % (2 if r["thumb"] else 4):
            raise ValueError(f"malformed block at {pc:#x}")
        hits += n
        if r["failed"]:
            failed += n * ticks
        if r["thumb"]:
            # Thumb blocks may contain both 16- and 32-bit instructions.
            thumb += n * ticks
            pcs[pc] += n * ticks
        else:
            # GetTicksForCode returns 1 and the A32 translator advances
            # linearly by 4, including the condition-failed prefix.
            for i in range(ticks):
                pcs[(pc + i * 4) & 0xffffffff] += n
    if slots <= 0 or controls != [slots] or sum(pcs.values()) != slots:
        raise ValueError(f"AddTicks {slots}, control {controls}, histogram {sum(pcs.values())}")
    return base, size, pcs, hits, failed, thumb


def attribute(pcs, base, size, log, elf, symbolizer, text):
    contents = log.read_text()
    spans = set(re.findall(r"melonDS code base=([0-9a-f]+) size=(\d+) edges=([0-9a-f]+) bytes=(\d+)",
                           contents, flags=re.I))
    if len(spans) != 1:
        raise ValueError("need an unambiguous JIT address range from the same run")
    (body, n, link, length), = spans
    arenas = [(int(body, 16), int(n), "Translated code"),
              (int(link, 16), int(length), "Translated code")]
    arenas.extend((int(addr, 16), int(n), "JIT native prefixes") for addr, n in
                  re.findall(r"melonDS cuts base=([0-9a-f]+) size=(\d+)", contents, flags=re.I))
    lines = Counter()
    static = {}
    for pc, count in pcs.items():
        if base <= pc < base + size:
            static[pc - base + text] = count
        else:
            area = next((name for lo, length, name in arenas if lo <= pc < lo + length), "Outside EXE")
            lines[area, "", "", 0] += count
    addresses = list(static)
    for first in range(0, len(addresses), 8192):
        result = subprocess.check_output(
            [symbolizer, "--obj=" + str(elf), "--output-style=JSON"],
            input="".join(hex(addr) + "\n" for addr in addresses[first:first + 8192]), text=True)
        for row in result.splitlines():
            obj = json.loads(row)
            frames = obj["Symbol"]
            site = next((x for x in frames if any(part in x["FileName"]
                         for part in ("/src/", "/symbian/", "/symbian-src/"))),
                        frames[0] if frames else None)
            key = (*symbol(site), site["Line"]) if site else ("Other", "", "", 0)
            lines[key] += static.pop(int(obj["Address"], 16))
    if static or sum(lines.values()) != sum(pcs.values()):
        raise ValueError("incomplete symbolization")
    return lines


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("profile", type=Path)
    p.add_argument("elf", type=Path)
    p.add_argument("log", type=Path)
    p.add_argument("--blocks", type=Path)
    p.add_argument("--start", default=9601, type=int)
    p.add_argument("--end", default=12600, type=int)
    p.add_argument("--pid", type=int)
    p.add_argument("--text", default=0x8000, type=lambda s: int(s, 0))
    p.add_argument("--symbolizer", default="llvm-symbolizer")
    p.add_argument("--output", type=Path)
    p.add_argument("--lines", type=Path)
    a = p.parse_args()
    blocks = a.blocks or Path(str(a.profile).removesuffix(".gz") + ".blocks")
    base, size, pcs, hits, failed, thumb = locations(a.profile, blocks, a.start, a.end, a.pid)
    lines = attribute(pcs, base, size, a.log, a.elf, a.symbolizer, a.text)
    by_symbol, categories = Counter(), Counter()
    for key, n in lines.items():
        by_symbol[key[:3]] += n
        categories[key[0]] += n
    frames, slots = a.end - a.start + 1, sum(pcs.values())
    print(f"{a.start}..{a.end} AddTicks == blocks == {slots}, {slots/frames:.0f} slots/frame")
    print(f"{hits/frames:.0f} blocks/frame, {failed/frames:.0f} failed-predicate slots/frame, "
          f"{thumb/frames:.0f} Thumb slots/frame attributed at block entry")
    for area, n in categories.most_common():
        print(f"{n/frames:10.0f}  {100*n/slots:6.2f}%  {area}")
    for path, data, extra in [(a.output, by_symbol, []), (a.lines, lines, ["line"])]:
        if path:
            with path.open("w", newline="") as f:
                out = csv.writer(f)
                out.writerow(["category", "file", "symbol", *extra, "slots", "per_frame", "percent"])
                for key, n in data.most_common():
                    out.writerow([*key, n, round(n/frames, 3), round(n*100/slots, 4)])


if __name__ == "__main__":
    main()
