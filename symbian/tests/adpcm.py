#!/usr/bin/env python3
"""Compare the ADPCM mixing loop of SPU.cpp with a plain model on ARM1176."""
from pathlib import Path
import os
import random
import re
import struct
import subprocess
import tempfile
from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM
from unicorn.arm_const import UC_ARM_REG_LR, UC_ARM_REG_R0, UC_ARM_REG_SP, UC_CPU_ARM_1176

root = Path(__file__).resolve().parents[2]
source = (root / "src/SPU.cpp").read_text()
body = re.search(r'RunADPCM\(ADPCMRun&\)\s*\{\s*asm\(R"\((.*?)\)"\);', source, re.S)[1]
clang = os.environ.get("ARM_CLANG", str(Path.home() / "symbian-sdk/bin/clang"))
with tempfile.TemporaryDirectory() as d:
    d = Path(d)
    (d / "a.s").write_text(".syntax unified\n.arm\n" + body)
    subprocess.run([clang, "--target=armv6-none-eabi", "-c", d / "a.s", "-o", d / "a.o"], check=True)
    objcopy = os.environ.get("ARM_OBJCOPY", "/opt/homebrew/opt/llvm/bin/llvm-objcopy")
    subprocess.run([objcopy, "-O", "binary", "-j", ".text", d / "a.o", d / "a.bin"], check=True)
    code = (d / "a.bin").read_bytes()

steps = [int(x, 0) for x in re.findall(r"0x[0-9A-Fa-f]+|\d+", re.search(
    r"ADPCMTable\[89\]\s*=\s*\{(.*?)\}", source, re.S)[1])]
assert len(steps) == 89
s32 = lambda v: (v & 0xffffffff) - ((v & 0x80000000) << 1)
s16 = lambda v: (v & 0xffff) - ((v & 0x8000) << 1)
sat = lambda v: max(-0x8000, min(0x7fff, v))
table = []
for step in range(89):
    for n in range(16):
        v = steps[step]
        diff = (v >> 3) + (v >> 2) * (n & 1) + (v >> 1) * (n >> 1 & 1) + v * (n >> 2 & 1)
        after = max(0, min(88, step + (-1, -1, -1, -1, 2, 4, 6, 8)[n & 7]))
        table.append((((-diff if n & 8 else diff) << 15) & 0xffffffff) | after)

CODE, STATE, MIX, DATA, TABLE, STACK = 0x10000, 0x20000, 0x21000, 0x22000, 0x30000, 0x48000
vm = Uc(UC_ARCH_ARM, UC_MODE_ARM)
vm.ctl_set_cpu_model(UC_CPU_ARM_1176)
vm.mem_map(0x10000, 0x40000)
vm.mem_write(CODE, code)
vm.mem_write(TABLE, struct.pack(f"<{len(table)}I", *table))
rng = random.Random(1)
runs = specials = 0
for _ in range(3000):
    n = rng.randint(1, 64)
    mix = [rng.getrandbits(32) for _ in range(n)]
    data = rng.randbytes(256)
    period = rng.choice((64, 300, 512, 760, 1024, 1500, 4000))
    reload = (0x10000 - period) << 16
    pos = rng.randint(8, 300)
    left, right = rng.randint(0, 0x7fff), rng.randint(0, 0x7fff)
    state = [right << 16 | left, MIX, MIX + 4 * n, rng.randint(0x10000 - period, 0xffff) << 16,
             512 << 16, reload, pos, rng.randint(pos + 1, 500), DATA, TABLE,
             rng.randint(0, 88), rng.randint(-0x8000, 0x7fff) & 0xffffffff, rng.getrandbits(32)]
    vm.mem_write(STATE, struct.pack("<13I", *state))
    vm.mem_write(MIX, struct.pack(f"<{n}I", *mix))
    vm.mem_write(DATA, data)
    vm.reg_write(UC_ARM_REG_R0, STATE)
    vm.reg_write(UC_ARM_REG_SP, STACK)
    vm.reg_write(UC_ARM_REG_LR, 0x4f000)
    vm.emu_start(CODE, 0x4f000)
    timer, entry, value, current, special, i = state[3], state[10], s32(state[11]), state[12], state[7], 0
    stopped = False
    while i < n and not stopped:
        timer += state[4]
        while timer >> 32:
            timer &= 0xffffffff
            if pos + 1 >= special:
                stopped = True
                break
            pos += 1
            entry = table[(entry & 255) * 16 + (data[pos >> 1] >> (pos & 1) * 4 & 15)]
            value = sat(value + (s32(entry) >> 15))
            timer += reload
            current = (value * left >> 16 & 0xffff) | (value * right >> 16 & 0xffff) << 16
        if not stopped:
            mix[i] = (sat(s16(mix[i]) + s16(current)) & 0xffff) | \
                     (sat(s16(mix[i] >> 16) + s16(current >> 16)) & 0xffff) << 16
            i += 1
    want = state[:1] + [MIX + 4 * i, MIX + 4 * n, timer] + state[4:6] + [pos] + state[7:10] + \
        [entry, value & 0xffffffff]
    got = list(struct.unpack("<13I", vm.mem_read(STATE, 52)))
    assert got[:12] == want and (stopped or got[12] == current), (got, want, current)
    assert list(struct.unpack(f"<{n}I", vm.mem_read(MIX, 4 * n))) == mix
    assert vm.reg_read(UC_ARM_REG_SP) == STACK
    runs += 1
    specials += stopped
print(f"PASS: {runs} runs, {specials} stopped at a special position")
