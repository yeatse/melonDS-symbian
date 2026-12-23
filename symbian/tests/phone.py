#!/usr/bin/env python3
"""Summarize one or two Nokia 808 perf.csv captures over the same interval."""
import argparse
import csv
from pathlib import Path


def read(path, start, end):
    with path.open(encoding="ascii", newline="") as src:
        rows = []
        for line, row in enumerate(csv.DictReader(src), 2):
            try:
                r = {k: int(v) for k, v in row.items()}
                if r["n"] <= 0 or r["wall_us"] <= 0:
                    raise ValueError("invalid frame or time count")
                if start <= r["frame"]-r["n"]+1 and r["frame"] <= end:
                    rows.append(r)
            except (TypeError, KeyError, ValueError) as exc:
                raise SystemExit(f"Invalid {path} line {line}. Close the game before copying.") from exc
    if not rows:
        raise SystemExit(f"No complete samples in {path} for this interval")
    return rows


def summarize(name, rows):
    def total(key):
        return sum(row[key] for row in rows)
    frames = total("n")
    fps = frames * 1e6 / total("wall_us")
    print(f"{name}   {frames} DS frames in {total('wall_us')/1e6:.3f}s")
    print(f"  {fps:.2f} FPS, {fps/59.8261:.1%} of real time")
    for key in ["core", "line", "raster", "read", "present", "pcm"]:
        us = sum(row["n"] * row[key+"_us"] for row in rows) / frames
        print(f"  {key:8s} {us/1000:7.3f} ms/frame")
    print(f"  GLES redraws {total('gl')}, software redraws {total('sw')}, "
          f"full-screen uploads avoided {total('reused_screens')}")
    if "gpu_lines" in rows[0]:
        print(f"  3D readbacks {total('reads'):,}, mixer batches {total('batches'):,}, "
              f"OBJ batches {total('sprite_batches'):,}, VRAM rows uploaded {total('tile_rows'):,}")
        print(f"  2D scanlines: {total('gpu_lines'):,} GPU, {total('cpu_lines'):,} CPU")
    if "reused_batches" in rows[0]:
        print(f"  Cached compositions {total('reused_batches'):,} ({total('reused_rows'):,} lines)")
        keys = ["tex_bytes","obj_bytes","bg_bytes","aux_bytes","soft_bytes","pad_bytes","screen_bytes"]
        print("  Uploads in bytes " + ", ".join(f"{k[:-6]}={total(k):,}" for k in keys if k in rows[0]))
    if "timer_samples" in rows[0]:
        print(f"  FBO switches {total('fbo_switches'):,}, swap "
              f"{sum(r['n']*r['swap_us'] for r in rows)/frames:.1f} us/frame")
        if total('timer_samples'):
            print(f"  GPU {total('gpu_us') / total('timer_samples') / 1000:.2f} ms "
                  f"over {total('timer_samples')} available query results")
        else:
            print("  GPU timer unavailable. Raster and swap are CPU-side intervals.")
    return fps


def require_complete(path, rows, start, end):
    cursor = start
    for r in rows:
        actual = r["frame"] - r["n"] + 1
        if actual != cursor:
            raise SystemExit(f"{path}: expected a window starting at {cursor}, got {actual}")
        cursor = r["frame"] + 1
    if cursor != end + 1:
        raise SystemExit(f"{path}: coverage ends at {cursor-1}, expected {end}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("file", type=Path)
    parser.add_argument("--compare", type=Path, help="second run, with the same input sequence")
    parser.add_argument("--complete", action="store_true",
                        help="require contiguous, identical windows covering the exact interval")
    parser.add_argument("--start", type=int, default=1)
    parser.add_argument("--end", type=int, default=2**32-1)
    args = parser.parse_args()
    first = read(args.file, args.start, args.end)
    if args.complete:
        require_complete(args.file, first, args.start, args.end)
    if not args.compare:
        summarize(args.file.name, first)
        return
    second = read(args.compare, args.start, args.end)
    def key(r):
        return (r["frame"], r["n"])
    if args.complete:
        require_complete(args.compare, second, args.start, args.end)
        if list(map(key, first)) != list(map(key, second)):
            parser.error("Mismatched sampling windows")
    shared = {key(r) for r in first} & {key(r) for r in second}
    if not shared:
        parser.error("No matching frame windows")
    a = summarize(str(args.file), [r for r in first if key(r) in shared])
    b = summarize(str(args.compare), [r for r in second if key(r) in shared])
    print(f"Throughput change over {len(shared)} shared windows {b/a-1:+.1%}")


if __name__ == "__main__":
    main()
