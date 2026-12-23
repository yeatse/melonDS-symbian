#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Compare two frames.rgb dumps of one replay, see docs/development.md.

A timing change moves the picture by a frame or two, so frames are compared
at the best small shift. The number of new pictures shows whether the game
itself still keeps its pace, which a lower cost per DS frame can hide.
"""
import argparse
from pathlib import Path

import numpy

SCREEN = 256 * 192
RECORD = numpy.dtype([("number", "<u4"), ("rgb", "u1", (2 * SCREEN, 4))])


def pictures(frames):
    rgb = frames["rgb"][:, :, :3]
    return sum(bool((a != b).any()) for a, b in zip(rgb, rgb[1:]))


def difference(a, b, shift):
    n = len(a)
    first, second = a["rgb"][max(0, shift):n + min(0, shift)], b["rgb"][max(0, -shift):n - max(0, shift)]
    wrong = [int((x[:, :3] != y[:, :3]).any(axis=1).sum()) for x, y in zip(first, second)]
    return sum(wrong) / len(wrong), max(wrong)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("before", type=Path)
    p.add_argument("after", type=Path)
    p.add_argument("--shift", type=int, default=4, help="largest shift to try")
    args = p.parse_args()
    a, b = (numpy.memmap(path, RECORD, "r") for path in (args.before, args.after))
    if len(a) <= args.shift or (a["number"] != b["number"]).any():
        p.error("the dumps cover different frames")
    print(f"{len(a)} frames, new pictures {pictures(a)} and {pictures(b)}")
    (mean, worst), shift = min((difference(a, b, s), abs(s), s) for s in range(-args.shift, args.shift + 1))[::2]
    print(f"after runs {-shift:+d} frames later: {mean:.1f} of {2 * SCREEN} pixels differ per frame, {worst} in the worst one")


if __name__ == "__main__":
    main()
