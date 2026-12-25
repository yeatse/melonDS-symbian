#!/usr/bin/env python3
"""Fuzz the block translator. The guest code is ARM as well, so Unicorn runs
the original instructions as the reference and the translation as the test.
Requires a C++20 compiler and the unicorn package."""
import ctypes
import argparse
import random
import struct
import subprocess
import tempfile
from pathlib import Path
from unicorn import UC_PROT_READ, UC_PROT_WRITE, Uc, UcError, UC_ARCH_ARM, UC_MODE_ARM, UC_HOOK_CODE, UC_ERR_READ_UNMAPPED
from unicorn.arm_const import *

root = Path(__file__).resolve().parents[2]
SOURCE = r'''
#include "recompiler.h"
#include <cstdio>
#include <vector>
using namespace belle::rec;
static std::vector<u32> code; static u32 base;
struct Env {
    bool v5;
    bool Windowed(u32) { return true; }
    bool Far() const { return v5; }
    bool Fetch(u32 a, bool t, u32 &op) {
        if (a < base || a + 4 > base + code.size() * 4) return false;
        op = t ? (code[(a - base) / 4] >> ((a & 2) * 8)) & 0xffff : code[(a - base) / 4];
        return true;
    }
    Port Find(u32, u32, u32, bool) { return {}; }
    BiosTable Service(u32) { return {}; }
    bool System(u32, u32 &) { return false; }
    bool Constant(u32 a, u32 &v) { return !(a & 3) && Fetch(a, false, v); }
    u32 CodeCost(u32, bool) { return 1; }
    u32 JumpCost(u32) { return 0; }
    u32 DataCost(u32 c, u32, u32, bool, bool, u32) { return c; }
};
int main() {
    static u32 out[65536];
    Assembler a(out, 65536);
    const Stubs s = EmitStubs(a);
    const u32 size = sizeof(s);
    fwrite(&size, 4, 1, stdout);
    fwrite(&s, sizeof(s), 1, stdout);
    fwrite(out, 4, s.end, stdout);
    fflush(stdout);
    u32 head[5]; // pc|T, v5, words of code, code base, live registers
    while (fread(head, 4, 5, stdin) == 5) {
        code.resize(head[2]); base = head[3];
        u32 live[16];
        if (fread(code.data(), 4, head[2], stdin) != head[2] || fread(live, 4, 16, stdin) != 16) return 1;
        Env env{bool(head[1])};
        Translator<Env> t(env, out, Block::MaxWords, s, head[1]);
        Block b{};
        const u32 ok = t.Run(head[0] & ~1u, head[0] & 1, s.end, head[4] ? live : nullptr, b);
        // The code for each access that meets a device, in slots of its own
        const u32 result[5] = {ok, ok ? b.words : 0, b.count, b.bytes, ok ? b.sites : 0};
        fwrite(result, 4, 5, stdout);
        fwrite(out, 4, result[1], stdout);
        for (u32 i = 0; i < result[4]; ++i) {
            static u32 slow[65536];
            Assembler e(slow, 65536);
            const u32 from = e.used = s.end + Block::MaxWords + i * SlowWords;
            EmitSlow(e, s, t.sites[i]);
            if (e.used > from + SlowWords) return 2;
            const Site &x = t.sites[i];
            const u32 item[7] = {x.at, SlowWords, x.words, x.fast, x.multi, x.addr, x.far};
            fwrite(item, 4, 7, stdout);
            fwrite(slow + from, 4, SlowWords, stdout);
        }
        fflush(stdout);
    }
}
'''

CODE, DATA, DATA2, OTHER = 0x02000000, 0x02100000, 0x02200000, 0x04000000
HOST, STACK, CTX, REGS, TABLE, HASH, CALLS = (0x30000000, 0x31000000, 0x32000000, 0x32001000,
                                               0x40000000, 0x33000000, 0x35000000)
BIAS = TABLE  # guest data is visible to translated code at +BIAS
FAR = 0x09000000  # FarBytes in window.h
AWAY = 0x10000000  # pages without memory there are at +AWAY, for the device
REGIDS = [UC_ARM_REG_R0 + i for i in range(13)] + [UC_ARM_REG_SP, UC_ARM_REG_LR]


class Tool:
    def __init__(self):
        self.dir = tempfile.TemporaryDirectory()
        exe = Path(self.dir.name) / 'gen'
        src = Path(self.dir.name) / 'gen.cpp'
        src.write_text(SOURCE)
        subprocess.run(['c++', '-std=c++20', '-O1', '-Wall', '-Wno-unused-private-field', '-I', root / 'symbian/cpu', src, '-o', exe], check=True)
        self.p = subprocess.Popen([exe], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        self.stubs = dict(zip('enter exit dispatch load store loadMulti storeMulti abort special interrupt end'.split(),
                              struct.unpack('<11I', self.read_stubs()[:44])))
        self.words = self.p.stdout.read(self.stubs['end'] * 4)

    def read_stubs(self):
        return self.p.stdout.read(struct.unpack('<I', self.p.stdout.read(4))[0])

    def translate(self, pc, v5, words, live):
        self.p.stdin.write(struct.pack('<5I', pc, v5, len(words), CODE, 1))
        self.p.stdin.write(struct.pack(f'<{len(words)}I', *words) + struct.pack('<16I', *live))
        self.p.stdin.flush()
        ok, n, count, size, sites = struct.unpack('<5I', self.p.stdout.read(20))
        native = self.p.stdout.read(n * 4) if ok else None
        self.slow = []
        for _ in range(sites):
            at, room, *more = struct.unpack('<7I', self.p.stdout.read(28))
            self.slow.append((at, self.p.stdout.read(room * 4), *more))
        return native, count, size


class Machine:
    """Runs translated code. Slow accesses use a small Python device."""
    def __init__(self, tool):
        self.tool = tool
        u = self.u = Uc(UC_ARCH_ARM, UC_MODE_ARM)
        u.ctl_set_cpu_model(UC_CPU_ARM_1176)
        for addr, size in ((HOST, 1 << 20), (STACK, 1 << 16), (CTX, 1 << 14), (HASH, 1 << 18),
                           (CALLS, 4096), (DATA + AWAY, 1 << 16), (DATA2 + AWAY, 1 << 16),
                           (TABLE - (8 << 20), 8 << 20)):
            u.mem_map(addr, size)
        u.mem_write(HOST, tool.words)
        self.pages = []
        # Three mapped pages per region, the fourth one takes the slow path.
        for region in (DATA, DATA2):
            for page in range(16):
                if page % 4 != 3:
                    index = (region >> 12) + page
                    # Stack loads of the ARM9 find the same memory further on.
                    self.pages.append(ctypes.create_string_buffer(4096 * 2))
                    memory = ctypes.addressof(self.pages[-1]) + 4095 & ~4095
                    for at in (0, FAR):
                        u.mem_map_ptr(BIAS + at + (index << 12), 4096, UC_PROT_READ | UC_PROT_WRITE, memory)
                    for entry in (TABLE, TABLE - (4 << 20)):
                        u.mem_write(entry - 4 - index * 4, struct.pack('<I', BIAS))
        u.mem_write(CTX, struct.pack('<18I', REGS, REGS + 60, TABLE, HASH, CALLS, CALLS + 4, CALLS + 8,
                                     HOST + tool.stubs['abort'] * 4, 0, 0, 0,
                                     CALLS + 12, CTX + 72, 0, 0, 0, 0, CALLS + 16))
        u.mem_write(CALLS, struct.pack('<5I', *[0xe12fff1e] * 5))
        u.hook_add(UC_HOOK_CODE, self.call, begin=CALLS, end=CALLS + 19)
        self.slow = 0
        self.costs = []

    @staticmethod
    def host(addr):
        return addr + (AWAY if addr >> 12 & 3 == 3 else BIAS)

    def everything(self):
        return b''.join(bytes(self.u.mem_read(self.host(region + at), 4096))
                        for region in (DATA, DATA2) for at in range(0, 1 << 16, 4096))

    def repair(self):
        """What Faulted in recompiler.cpp does"""
        u, reg = self.u, lambda n: UC_ARM_REG_SP if n == 13 else UC_ARM_REG_R0 + n
        at = (u.reg_read(UC_ARM_REG_PC) - HOST) // 4
        for index, (start, code, words, fast, multi, addr, far) in enumerate(self.tool.slow):
            if fast and start <= at <= start + words:
                break
        else:
            raise AssertionError('fault at an unknown place')
        if multi and at > start:
            base = u.reg_read(UC_ARM_REG_R0) - u.reg_read(UC_ARM_REG_R2) - (FAR if far else 0)
            for n in range(start + 1, at):
                op = self.r32(HOST + n * 4)
                if op & 0x0fff0000 == 0x08b00000: base -= 4 * bin(op & 0xffff).count('1')
                elif op & 0x0fff0fff == 0x04900004: base -= 4
            u.reg_write(UC_ARM_REG_R0, base & 0xffffffff)
        self.place(index)
        return HOST + start * 4

    def place(self, index):
        at, to = self.tool.slow[index][0], self.tool.stubs['end'] + 1400 + index * 64
        self.u.mem_write(HOST + to * 4, self.tool.slow[index][1])
        self.w32(HOST + at * 4, 0xea000000 | (to - at - 2) & 0xffffff)
        self.u.ctl_remove_cache(HOST, HOST + (1 << 20))

    def r32(self, a): return struct.unpack('<I', self.u.mem_read(a, 4))[0]
    def w32(self, a, v): self.u.mem_write(a, struct.pack('<I', v & 0xffffffff))

    def call(self, u, pc, size, _):
        addr, desc, frame = (u.reg_read(x) for x in (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2))
        if pc == CALLS + 16:
            # Every page that exists is in the tables, so this needs new code.
            at = (desc - HOST) // 4 - 1
            index = [s[0] for s in self.tool.slow].index(at)
            self.place(index)
            self.clobber(0xdeadbeef)
            return
        self.slow += 1
        info = self.r32(desc + 4)
        host = self.host(addr)
        kind = (pc - CALLS) // 4
        if kind == 2:
            regs, load = info & 0xffff, info >> 16 & 1
            self.costs.append(info >> 17)
            result = 0
            for g in range(16):
                if regs >> g & 1:
                    host = self.host(addr)
                    if load:
                        v = self.r32(host & ~3)
                        if g == 15: result = v
                        else: self.w32(frame + g * 4, v)
                    else:
                        self.w32(host & ~3, self.r32(frame + g * 4))
                    addr += 4
        else:
            rd, k = info >> 12 & 15, info >> 16 & 15
            self.costs.append(info & 4095)
            result = 0
            if kind == 0:
                if k == 0:
                    v = self.r32(host & ~3); s = (addr & 3) * 8
                    result = (v >> s | v << (32 - s)) & 0xffffffff if s else v
                elif k == 1: result = u.mem_read(host, 1)[0]
                elif k == 2: result = struct.unpack('<H', u.mem_read(host & ~1, 2))[0]
                elif k == 3: result = struct.unpack('<b', u.mem_read(host, 1))[0] & 0xffffffff
                elif k == 4: result = struct.unpack('<h', u.mem_read(host & ~1, 2))[0] & 0xffffffff
                elif k == 6:
                    result = self.r32(host); self.w32(host, self.r32(frame + (info >> 20) * 4))
                elif k == 7:
                    result = u.mem_read(host, 1)[0]
                    u.mem_write(host, bytes([self.r32(frame + (info >> 20) * 4) & 255]))
                else:
                    result = self.r32(host); self.w32(frame + rd * 4 + 4, self.r32(self.host(addr + 4)))
            else:
                v = self.r32(frame + rd * 4)
                if k == 0: self.w32(host & ~3, v)
                elif k == 1: u.mem_write(host, bytes([v & 255]))
                elif k == 2: u.mem_write(host & ~1, struct.pack('<H', v & 65535))
                else: self.w32(host, v); self.w32(self.host(addr + 4), self.r32(frame + rd * 4 + 4))
        self.clobber(result)

    def clobber(self, result):
        """Everything a C++ function may change"""
        u = self.u
        for reg in (UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_R12):
            u.reg_write(reg, 0xdeadbeef)
        u.reg_write(UC_ARM_REG_CPSR, (u.reg_read(UC_ARM_REG_CPSR) & 0x0fffffff) | random.getrandbits(4) << 28)
        u.reg_write(UC_ARM_REG_R0, result)

    def run(self, native, regs, cpsr, data):
        u = self.u
        at = HOST + self.tool.stubs['end'] * 4
        u.ctl_remove_cache(at, at + 8192)
        u.mem_write(at, native)
        u.mem_write(REGS, struct.pack('<16I', *regs, cpsr))
        for region, d in zip((DATA, DATA2), data):
            for i in range(0, 1 << 16, 4096):
                u.mem_write(self.host(region + i), d[i:i + 4096])
        self.slow = 0
        self.costs = []
        u.reg_write(UC_ARM_REG_SP, STACK + 0x8000)
        saved = [random.getrandbits(32) for _ in range(8)]
        for i, v in enumerate(saved):
            u.reg_write(UC_ARM_REG_R4 + i, v)
        u.reg_write(UC_ARM_REG_LR, CALLS + 0x800)
        u.reg_write(UC_ARM_REG_R0, CTX)
        u.reg_write(UC_ARM_REG_R1, at)
        u.reg_write(UC_ARM_REG_R2, 1 << 20)
        start = HOST + self.tool.stubs['enter'] * 4
        while start:
            try:
                u.emu_start(start, CALLS + 0x800, count=100000)
                start = 0
            except UcError as error:
                if error.errno != UC_ERR_READ_UNMAPPED: raise
                start = self.repair()
        assert u.reg_read(UC_ARM_REG_PC) == CALLS + 0x800, 'did not return'
        assert u.reg_read(UC_ARM_REG_SP) == STACK + 0x8000, 'stack'
        assert [u.reg_read(UC_ARM_REG_R4 + i) for i in range(8)] == saved, 'callee-saved registers'
        out = struct.unpack('<16I', u.mem_read(REGS, 64))
        cycles, pc, aux = struct.unpack('<iII', u.mem_read(CTX + 32, 12))
        return (list(out[:15]), out[15], pc, aux, (1 << 20) - cycles,
                self.everything())


class Reference:
    def __init__(self):
        self.engines = {}
        for v5, model in ((1, UC_CPU_ARM_946), (0, UC_CPU_ARM_TI925T)):
            u = Uc(UC_ARCH_ARM, UC_MODE_ARM)
            u.ctl_set_cpu_model(model)
            u.mem_map(CODE, 1 << 16)
            u.mem_map(DATA, 1 << 16)
            u.mem_map(DATA2, 1 << 16)
            self.engines[v5] = u

    def run(self, words, pc, v5, regs, cpsr, data, steps, stop):
        u = self.engines[v5]
        u.ctl_remove_cache(CODE, CODE + 4096)
        u.mem_write(CODE, struct.pack(f'<{len(words)}I', *words))
        u.mem_write(DATA, data[0])
        u.mem_write(DATA2, data[1])
        u.reg_write(UC_ARM_REG_CPSR, (cpsr & 0xf8000000) | 0x1f | (pc & 1) << 5)
        for i, v in enumerate(regs):
            u.reg_write(REGIDS[i], v)
        at = pc
        for n in range(steps):
            if at & ~1 in stop and n:
                break
            u.emu_start(at, 0xfffffff0, count=1)
            at = u.reg_read(UC_ARM_REG_PC) | (u.reg_read(UC_ARM_REG_CPSR) >> 5 & 1)
            if not CODE + (pc & ~1 & 0xfff) <= at & ~1 < CODE + len(words) * 4:
                break
        c = u.reg_read(UC_ARM_REG_CPSR)
        return ([u.reg_read(REGIDS[i]) for i in range(15)], c, at,
                bytes(u.mem_read(DATA, 1 << 16)) + bytes(u.mem_read(DATA2, 1 << 16)))


def arm(rng, v5):
    """One random guest instruction. r9 and r4 point to data, r13 too."""
    cond = rng.choice([14] * 8 + list(range(14))) << 28
    free = [0, 1, 2, 3, 5, 6, 7, 10, 11, 12, 14]
    r = lambda: rng.choice(free + [4, 8, 9, 13])
    d = lambda: rng.choice(free)
    base = lambda: rng.choice([4, 9, 13])
    k = rng.random()
    if k < 0.42:
        code = rng.randrange(16)
        s = 1 if 8 <= code < 12 else rng.randrange(2)
        n = rng.choice([r(), r(), r(), 15])
        rd = 0 if 8 <= code < 12 else d()
        w = cond | code << 21 | s << 20 | (0 if code in (13, 15) else n) << 16 | rd << 12
        f = rng.randrange(3)
        if f == 0:
            return w | 1 << 25 | rng.getrandbits(12)
        if f == 1:
            return w | rng.getrandbits(5) << 7 | rng.randrange(4) << 5 | rng.choice([r(), r(), 15])
        if n == 15:
            w = w & ~(15 << 16) | (0 if code in (13, 15) else r()) << 16
        return w | r() << 8 | rng.randrange(4) << 5 | 0x10 | r()
    if k < 0.50:
        a, b = rng.sample(free, 2)
        rm, rs = rng.sample([x for x in free if x not in (a, b)], 2)
        f = rng.randrange(6 if v5 else 3)
        s = rng.randrange(2) << 20
        if f == 0: return cond | s | a << 16 | rs << 8 | 0x90 | rm
        if f == 1: return cond | 1 << 21 | s | a << 16 | b << 12 | rs << 8 | 0x90 | rm
        if f == 2: return cond | rng.choice([4, 5, 6, 7]) << 21 | s | a << 16 | b << 12 | rs << 8 | 0x90 | rm
        if f == 3: return cond | 0x016f0f10 | a << 12 | rm
        if f == 4: return cond | 0x01000050 | rng.randrange(4) << 21 | rs << 16 | a << 12 | rm
        o = rng.choice([0x01000080, 0x01200080, 0x012000a0, 0x01400080, 0x01600080])
        w = cond | o | a << 16 | rs << 8 | rm | rng.randrange(2) << 6
        if o != 0x01600080 and o != 0x012000a0: w |= b << 12
        if o in (0x01000080, 0x01400080, 0x01600080): w |= rng.randrange(2) << 5
        return w
    if k < 0.80:
        n, rd = base(), d()
        p, u, w = rng.randrange(2), rng.randrange(2), rng.randrange(2)
        if not p: w = 0
        half = rng.random() < 0.45
        if not half:
            b, l = rng.randrange(2), rng.randrange(2)
            off = rng.randrange(256) if b else rng.randrange(64) * 4
            if rng.random() < 0.1: off = rng.randrange(4096)
            if w or not p or not b: off &= ~3  # the reference cannot rotate
            word = cond | 1 << 26 | p << 24 | u << 23 | b << 22 | w << 21 | l << 20 | n << 16 | rd << 12
            if rng.random() < 0.2:
                # small register offset is prepared by the caller in r8
                rd2 = rng.choice([x for x in free if x != 8])
                return (word & ~(15 << 12)) | rd2 << 12 | 1 << 25 | rng.randrange(3) << 7 | 8
            return word | off
        l, sh = rng.choice([(0, 1), (1, 1), (1, 2), (1, 3)] + ([(0, 2), (0, 3)] if v5 else []))
        off = rng.randrange(128) if (l, sh) == (1, 2) else rng.randrange(64) * 2
        if not l and sh > 1:
            rd = rng.choice([0, 2, 6, 10])
            off = off & ~7
        if w or not p: off &= ~3
        word = cond | p << 24 | u << 23 | w << 21 | l << 20 | n << 16 | rd << 12 | 0x90 | sh << 5
        if rng.random() < 0.2 and rd != 8 and (l or sh == 1):
            return word | 8
        return word | 1 << 22 | (off & 0xf0) << 4 | (off & 15)
    if k < 0.90:
        n = base()
        regs = 0
        for x in rng.sample(free, rng.randrange(1, 9)): regs |= 1 << x
        load = rng.randrange(2)
        if not load and rng.random() < 0.1: regs |= 1 << n
        return cond | 4 << 25 | rng.randrange(4) << 23 | rng.randrange(2) << 21 | load << 20 | n << 16 | regs
    if k < 0.93:
        return cond | 0x010f0000 | d() << 12
    if k < 0.95:
        if v5 and rng.randrange(2):  # the ARMv4 reference has no Q flag
            return cond | 0x0128f000 | d()
        return cond | 0x0328f000 | rng.getrandbits(4) | 2 << 8
    if k < 0.96:
        return cond | 0x01000090 | rng.randrange(2) << 22 | base() << 16 | d() << 12 | d()
    if k < 0.97:  # literal load
        return cond | 0x059f0000 | d() << 12 | rng.randrange(0, 24) * 4
    return cond | 0x0a000000 | rng.randrange(0, 12)


def thumb(rng):
    k = rng.random()
    lo = lambda: rng.choice([0, 1, 2, 3, 5, 6, 7])
    if k < 0.3: return rng.randrange(0, 0x1800) & ~7 | lo()
    if k < 0.4: return 0x1800 | rng.getrandbits(11) & ~7 | lo()
    if k < 0.5: return 0x2000 | rng.randrange(4) << 11 | lo() << 8 | rng.getrandbits(8)
    if k < 0.65: return 0x4000 | rng.randrange(16) << 6 | rng.randrange(8) << 3 | lo()
    if k < 0.7:
        op = rng.randrange(3)
        hd, hs = rng.choice([0, 1, 5, 10, 11, 12, 14]), rng.randrange(15)
        return 0x4400 | op << 8 | (hd & 8) << 4 | hs << 3 | hd & 7
    if k < 0.73: return 0x4800 | lo() << 8 | rng.randrange(20)
    if k < 0.83:
        f = rng.choice([0x6000, 0x6800, 0x7000, 0x7800, 0x8000, 0x8800])
        return f | rng.getrandbits(5) << 6 | 4 << 3 | lo()
    if k < 0.87: return rng.choice([0x9000, 0x9800]) | lo() << 8 | rng.randrange(64)
    if k < 0.89: return rng.choice([0xa000, 0xa800]) | lo() << 8 | rng.getrandbits(8)
    if k < 0.91: return 0xb000 | rng.randrange(2) << 7 | rng.randrange(16)
    if k < 0.95: return rng.choice([0xb400, 0xbc00]) | (rng.getrandbits(8) & ~16 or 1)
    if k < 0.97: return rng.choice([0xc000, 0xc800]) | 4 << 8 | (rng.getrandbits(8) & ~16 or 1)
    return 0xd000 | rng.randrange(14) << 8 | rng.randrange(0, 10)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--count', type=int, default=20000)
    p.add_argument('--seed', type=int, default=1)
    p.add_argument('--verbose', action='store_true')
    args = p.parse_args()
    tool, ref = Tool(), Reference()
    m = Machine(tool)
    checked = slow = instructions = words_out = interpreted = 0
    for case in range(args.count):
        rng = random.Random(args.seed * 1000003 + case)
        random.seed(case)
        v5, t = rng.randrange(2), rng.random() < 0.35
        n = rng.choice([1, 1, 2, 4, 12])
        if t:
            half = [thumb(rng) for _ in range(n)] + [0xe7fe] * 40
            if len(half) & 1: half.append(0xe7fe)
            words = [half[i] | half[i + 1] << 16 for i in range(0, len(half), 2)]
        else:
            words = [arm(rng, v5) for _ in range(n)] + [0xeafffffe] * 30
        call = False
        # Every way to reach an address held in a register or in memory.
        if rng.random() < 0.3:
            # Branches in the body must not land inside the tail.
            if t:
                for i in range(n):
                    if half[i] >> 12 == 13:
                        half[i] = half[i] & 0xff00 | min(half[i] & 255, n - i - 2) & 255
                # mov r0,pc; add r0,#13 gives the address behind the tail
                tail = rng.choice([[0x4678, 0x3003, 0x4700], [0x4678, 0x3003, 0x4687],
                                   [0x4678, 0x3005, 0xb401, 0xbd00], [0xf000, 0xf800],
                                   [0x46c0, 0x4678, 0x3003, 0x4686, 0x4770]])
                call = tail[0] == 0xf000
                half = half[:n] + tail + [0xe7fe] * 40
                n = len(half) - 40
                if len(half) & 1: half.append(0xe7fe)
                words = [half[i] | half[i + 1] << 16 for i in range(0, len(half), 2)]
            else:
                for i in range(n):
                    if words[i] >> 24 & 15 == 10:
                        words[i] = words[i] & 0xff000000 | min(words[i] & 0xffffff, n - i - 2) & 0xffffff
                c = rng.choice([14, 14, rng.randrange(14)]) << 28
                skip = lambda k: 0xe28fe000 | (k - 1) * 4  # add lr,pc,#..
                tail = rng.choice([[skip(1), c | 0x012fff1e], [skip(1), c | 0x01a0f00e],
                                   [skip(2), 0xe92d4007, c | 0x08bd8007], [skip(2), 0xe52de004, c | 0x049df004],
                                   [c | 0x0b000000], [c | 0x028ff000 | 0], [skip(1), c | 0x028ef000],
                                   [0xe321f0df], [c | 0x0321f01f], [0xe10f0000, 0xe38000c0, c | 0x0121f000]]
                                  + ([[skip(1), c | 0x012fff3e]] if v5 else []))
                call = tail[0] & 0x0f000000 == 0x0b000000
                words = words[:n] + tail + [0xeafffffe] * 30
                n += len(tail)
        end = CODE + n * (2 if t else 4)
        regs = [rng.choice([rng.getrandbits(32), rng.getrandbits(8), 0, 0xffffffff, 0x80000000]) for _ in range(15)]
        spot = lambda: rng.choice([0x4800, 0x4f80, 0x6f80, 0x7400, 0x7f80])
        regs[4] = DATA + spot() + rng.randrange(0, 64) * 4
        regs[9] = DATA2 + spot() + rng.randrange(0, 64) * 4
        regs[13] = DATA2 + 0x4000 + spot() + rng.randrange(0, 64) * 4
        regs[8] = rng.randrange(0, 32) * 4
        cpsr = rng.getrandbits(4) << 28 | 0x1f | t << 5
        data = [rng.randbytes(1 << 16) for _ in range(2)]
        pc = CODE | t
        # Follow the exits until the endless loop behind the test code. The
        # stand-in for the interpreter is the reference itself.
        state, at, trail = (regs, cpsr, data), pc, []
        for _ in range(64):
            if at & ~1 >= end:
                break
            native, count, size = tool.translate(at, v5, words, state[0] + [0])
            assert native is not None, 'translation failed'
            trail.append((at, native))
            got = m.run(native, *state)
            slow += m.slow
            instructions += count
            words_out += len(native) // 4
            mem = [got[5][:1 << 16], got[5][1 << 16:]]
            state, at = (got[0], got[1], mem), got[2]
            assert got[3] != 3, 'unexpected abort'
            if got[3] == 1:
                step = ref.run(words, at, v5, *state, 1, set())
                interpreted += 1
                state = (step[0], step[1] & ~0x3f | cpsr & 0x3f, [step[3][:1 << 16], step[3][1 << 16:]])
                at = step[2]
        want = ref.run(words, pc, v5, regs, cpsr, data, 64, {at & ~1})
        got = (state[0], state[1], at, got[3], 0, state[2][0] + state[2][1])
        # Nothing passes condition flags to a function, so calls drop them.
        mask = (0 if call else 0xf0000000) | (0x08000000 if v5 else 0)
        ok = want[2] == at and want[3] == got[5] and want[0] == got[0] and not (want[1] ^ got[1]) & mask
        checked += 1
        if not ok:
            from textwrap import wrap
            print(f'case {case} v5={v5} thumb={t} n={n}')
            print(' guest', ' '.join(f'{w:08x}' for w in words[:n + 1]))
            for at, native in trail:
                print(f' {at:08x}', '\n          '.join(wrap(' '.join(f'{x[0]:08x}' for x in struct.iter_unpack('<I', native)), 100)))
            print(f' pc {got[2]:08x} want {want[2]:08x} aux {got[3]:x} cpsr {got[1]:08x} want {want[1]:08x}')
            for i in range(15):
                if got[0][i] != want[0][i]:
                    print(f'  r{i} {got[0][i]:08x} want {want[0][i]:08x} start {regs[i]:08x}')
            for i in range(len(want[3])):
                if want[3][i] != got[5][i]:
                    print(f'  memory {i:x}: {got[5][i]:02x} want {want[3][i]:02x}')
                    break
            raise SystemExit(1)
    print(f'PASS: {checked} blocks, {instructions} guest instructions, {slow} slow accesses, '
          f'{interpreted} interpreted, {words_out / instructions:.1f} words each')


if __name__ == '__main__':
    main()
