#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Build mic.nds, a test program for the microphone and the touch screen."""
import os, pathlib, struct, subprocess, sys, tempfile

here = pathlib.Path(__file__).resolve().parent
sdk = pathlib.Path(os.environ.get("SYMBIAN_SDK", pathlib.Path.home() / "symbian-sdk")) / "bin"


def part(define, address, cpu, tmp):
    obj, out, script = tmp / "a.o", tmp / "a.bin", tmp / "a.ld"
    script.write_text("SECTIONS { . = %#x; .all : { *(.start) *(.text*) *(.rodata*) *(.data*) *(.bss*) } /DISCARD/ : { *(.ARM.*) *(.comment) *(.note*) } }" % address)
    subprocess.run([sdk / "clang", "--target=arm-none-eabi", f"-mcpu={cpu}", "-marm", "-mfloat-abi=soft", "-O2",
                    "-ffreestanding", "-fno-unwind-tables", "-fno-builtin", f"-D{define}", "-c", here / "mic.c", "-o", obj], check=True)
    subprocess.run([sdk / "ld.lld", "-T", script, "--oformat=binary", "-e", "_start", obj, "-o", out], check=True)
    data = out.read_bytes()
    return data + bytes(-len(data) % 512)


with tempfile.TemporaryDirectory() as folder:
    folder = pathlib.Path(folder)
    arm9 = part("ARM9", 0x02000000, "arm946e-s", folder)
    arm7 = part("ARM7", 0x02380000, "arm7tdmi", folder)
header = bytearray(0x8000)
header[0:16] = b"MIC TEST\0\0\0\0MICE"
struct.pack_into("<8I", header, 0x20, 0x8000, 0x02000000, 0x02000000, len(arm9),
                 0x8000 + len(arm9), 0x02380000, 0x02380000, len(arm7))
struct.pack_into("<I", header, 0x84, 0x4000)
rom = bytes(header) + arm9 + arm7
rom += b"\xff" * ((1 << 20) - len(rom))
pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else "mic.nds").write_bytes(rom)
