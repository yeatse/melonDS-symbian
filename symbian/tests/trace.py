#!/usr/bin/env python3
"""Expand a list of "frames,hexmask[,x,y]" items into a replay file."""
import argparse
import struct
from pathlib import Path


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("text", type=Path)
    p.add_argument("output", type=Path)
    p.add_argument("--game", default="IRBJ", help="four letter game code")
    a = p.parse_args()
    frames = bytearray()
    for item in a.text.read_text().split():
        count, mask, *touch = item.split(",")
        mask = int(mask, 16)
        x, y = map(int, touch) if touch else (255, 255)
        for i in range(int(count)):
            # A negative mask is pressed for 5 of 12 frames
            keys = mask if mask >= 0 else -mask if i % 12 < 5 else 0
            frames += struct.pack("<HBB", keys, x, y)
    # No expected checksum: the run itself reports the ones it got
    header = struct.pack("<I4sII", 0x3153444D, a.game.encode("ascii"), len(frames) // 4, 0)
    a.output.write_bytes(header + frames)
    print(f"{len(frames) // 4} frames")


if __name__ == "__main__":
    main()
