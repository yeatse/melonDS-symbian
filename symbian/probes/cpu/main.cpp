// SPDX-License-Identifier: GPL-3.0-or-later
// Measures the memory system of the phone's ARM11 and what a program may do
// there: caches, translation of addresses, prefetching, handlers for faults.
// Everything risky runs in a thread of its own after a line in the report, so
// the report tells what stopped it. The screen shows a note at the end.
#include "../app/paths.h"
#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <e32debug.h>
#include <e32std.h>
#include <f32file.h>
#include <hal.h>

namespace {
using u32 = std::uint32_t;
RFs fs;
RFile report;
RChunk codeChunk, dataChunk;
u32 *code, *data;
constexpr u32 CodeBytes = 2u << 20, DataBytes = 4u << 20, Line = 8; // words
u32 seed = 1;

void Log(const char *format, ...) {
    char line[400];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof(line) - 2, format, args);
    va_end(args);
    RDebug::Printf("cpuprobe %.200s", line);
    strcat(line, "\n");
    report.Write(TPtrC8(reinterpret_cast<const TUint8 *>(line), TInt(strlen(line))));
    report.Flush();
}
u32 Now() {
    TTime t;
    t.UniversalTime();
    return u32(t.Int64());
}
u32 Random(u32 n) {
    seed = seed * 1664525 + 1013904223;
    return u32(std::uint64_t(seed) * n >> 32);
}
u32 order[131072];
void Shuffle(u32 n, bool random) {
    for (u32 i = 0; i < n; ++i)
        order[i] = i;
    if (random)
        for (u32 i = n - 1; i; --i)
            std::swap(order[i], order[Random(i + 1)]);
}
// Runs a function until 30 ms have passed. Picoseconds per unit of work.
template <class F> u32 Time(u32 units, F &&f) {
    f();
    u32 rounds = 0, start = Now(), end;
    while (Now() == start) {}
    start = Now();
    do {
        f();
        ++rounds;
        end = Now();
    } while (end - start < 30000);
    return u32(std::uint64_t(end - start) * 1000000 / (std::uint64_t(rounds) * units));
}
void __attribute__((noinline)) Call(const u32 *at, u32 a = 0, u32 b = 0) {
    reinterpret_cast<void (*)(u32, u32)>(u32(at))(a, b);
}
constexpr u32 Return = 0xe12fff1e, Nop = 0xe1a00000;
u32 Jump(u32 from, u32 to) { return 0xea000000 | ((to - from - 2) & 0xffffff); }
void Publish(u32 words) { User::IMB_Range(code, code + words); }

void Clock() {
    for (u32 i = 0; i < 1024; ++i)
        code[i] = 0xe2800001; // add r0,r0,#1
    code[1024] = Return;
    Publish(1025);
    const u32 ps = Time(1024 * 16, [] { for (int i = 0; i < 16; ++i) Call(code); });
    TInt khz = 0;
    HAL::Get(HAL::ECPUSpeed, khz);
    Log("clock: one add %u ps, HAL says %d kHz", ps, khz);
}
void Loads() {
    for (const bool random : {false, true})
        for (u32 kb = 4; kb <= 4096; kb *= 2) {
            const u32 n = kb * 1024 / 32;
            Shuffle(n, random);
            for (u32 i = 0; i < n; ++i)
                data[order[i] * Line] = u32(data + order[(i + 1) % n] * Line);
            const u32 steps = std::max(n, 4096u);
            const u32 ps = Time(steps, [&] {
                u32 p = u32(data);
                for (u32 i = steps / 4; i; --i)
                    asm volatile("ldr %0,[%0]\n ldr %0,[%0]\n ldr %0,[%0]\n ldr %0,[%0]" : "+r"(p));
            });
            Log("load %s %u KB: %u ps", random ? "random" : "sequential", kb, ps);
        }
    // One line per page, so that only the translation of addresses misses.
    for (u32 pages = 4; pages <= 512; pages *= 2) {
        Shuffle(pages, true);
        const auto at = [](u32 i) { return data + i * 1024 + (i % 128) * Line; };
        for (u32 i = 0; i < pages; ++i)
            *at(order[i]) = u32(at(order[(i + 1) % pages]));
        const u32 ps = Time(4096, [&] {
            u32 p = u32(at(0));
            for (u32 i = 1024; i; --i)
                asm volatile("ldr %0,[%0]\n ldr %0,[%0]\n ldr %0,[%0]\n ldr %0,[%0]" : "+r"(p));
        });
        Log("load from %u pages: %u ps", pages, ps);
    }
}
void Streams() {
    const u32 lines = 1u << 15; // 1 MiB
    for (const u32 ahead : {0u, 32u, 64u, 128u, 256u})
        Log("read 1 MB, pld %u ahead: %u ps per line", ahead, Time(lines, [&] {
            u32 p = u32(data), n = lines;
            if (ahead)
                asm volatile("1: pld [%0,%2]\n ldmia %0!,{r4-r11}\n subs %1,%1,#1\n bne 1b"
                             : "+r"(p), "+r"(n) : "r"(ahead) : "r4", "r5", "r6", "r7", "r8", "r9", "r10", "r11", "cc", "memory");
            else
                asm volatile("1: ldmia %0!,{r4-r11}\n subs %1,%1,#1\n bne 1b"
                             : "+r"(p), "+r"(n) : : "r4", "r5", "r6", "r7", "r8", "r9", "r10", "r11", "cc", "memory");
        }));
    Log("write 1 MB with stm: %u ps per line", Time(lines, [&] {
        u32 p = u32(data), n = lines;
        asm volatile("1: stmia %0!,{r4-r11}\n subs %1,%1,#1\n bne 1b"
                     : "+r"(p), "+r"(n) : : "cc", "memory");
    }));
    Log("write one word of each line in 1 MB: %u ps", Time(lines, [&] {
        u32 p = u32(data), n = lines;
        asm volatile("1: str %1,[%0],#32\n subs %1,%1,#1\n bne 1b" : "+r"(p), "+r"(n) : : "cc", "memory");
    }));
    Log("write every halfword of 1 MB: %u ps per line", Time(lines, [&] {
        u32 p = u32(data), n = lines * 16;
        asm volatile("1: strh %1,[%0],#2\n subs %1,%1,#1\n bne 1b" : "+r"(p), "+r"(n) : : "cc", "memory");
    }));
}
void Fetches() {
    for (u32 kind = 0; kind < 3; ++kind)
        for (u32 kb = 4; kb <= 2048; kb *= 2) {
            const u32 n = kb * 1024 / 32 - 1;
            if (kind == 2) { // straight code
                std::fill_n(code, n * Line, Nop);
            } else {
                Shuffle(n, kind);
                if (kind) // the first one is the entry
                    std::swap(order[0], *std::find(order, order + n, 0u));
                for (u32 i = 0; i < n; ++i)
                    code[order[i] * Line] = i + 1 < n ? Jump(order[i] * Line, order[i + 1] * Line)
                                                      : Jump(order[i] * Line, n * Line);
            }
            code[n * Line] = Return;
            Publish((n + 1) * Line);
            const u32 repeat = std::max(1u, 4096 / n);
            const u32 ps = Time(n * repeat, [&] { for (u32 i = 0; i < repeat; ++i) Call(code); });
            Log("fetch %s %u KB: %u ps per line", kind == 0 ? "sequential jumps" : kind ? kind == 1 ? "random jumps" : "straight code" : "", kb, ps);
        }
}
// Blocks of six lines in random order over 1 MB, like translated code. The
// first line of each may ask for the next ones.
void Prefetch(u32 kind) {
    constexpr u32 Size = 6;
    const u32 n = (1u << 20) / 32 / Size;
    Shuffle(n, true);
    std::swap(order[0], *std::find(order, order + n, 0u));
    for (u32 i = 0; i < n; ++i) {
        const u32 at = order[i] * Size * Line;
        u32 *p = code + at;
        std::fill_n(p, Size * Line, Nop);
        const auto line = [&](u32 k) { return 0xe28f1000 | ((k * Line - 2) * 4); }; // add r1,pc,#..
        switch (kind) {
        case 1: // CP15 prefetch instruction cache line, one line
        case 2: // three lines
            p[0] = line(1);
            p[1] = 0xee071f3d; // mcr p15,0,r1,c7,c13,1
            if (kind == 2) {
                p[2] = 0xe2811020;
                p[3] = 0xee071f3d;
                p[4] = 0xe2811020;
                p[5] = 0xee071f3d;
            }
            break;
        case 3: // the whole range
            p[0] = line(1);
            p[1] = 0xe2812000 | (Size - 2) * 32; // add r2,r1,#..
            p[2] = 0xec412f1c; // mcrr p15,1,r2,r1,c12: end, start. ARM1136 only
            break;
        case 4: // data prefetch, helps if there is a second level
            p[0] = line(1);
            p[1] = 0xf5d1f000; // pld [r1]
            p[2] = 0xf5d1f020;
            p[3] = 0xf5d1f040;
            p[4] = 0xf5d1f060;
            break;
        }
        p[Size * Line - 1] = i + 1 < n ? Jump(at + Size * Line - 1, order[i + 1] * Size * Line) : Return;
    }
    Publish(n * Size * Line);
    static const char *const names[] = {"no prefetch", "one line with MCR", "three lines with MCR", "range with MCRR", "PLD"};
    const u32 ps = Time(n, [] { Call(code); });
    Log("blocks of 6 lines, %s: %u ps each", names[kind], ps);
}

// --- faults ---------------------------------------------------------------
u32 faultPc, faults, slot;
u32 dump[96];
bool patch;
void Handler(TExcType type) {
    volatile u32 here = 0;
    const u32 *p = const_cast<const u32 *>(&here);
    if (!faults++) {
        memcpy(dump, p, sizeof(dump));
        dump[0] = type;
        slot = 0;
        for (u32 i = 1; i < 96 && !slot; ++i)
            if (p[i] == faultPc)
                slot = i;
    }
    if (slot && patch)
        const_cast<u32 *>(p)[slot] += 4;
    else
        User::Exit(77);
}
u32 result[4];
void Fault(u32 address, const char *name) {
    // Returns the loaded value and two registers that have to survive.
    const u32 body[] = {0xe92d4070, 0xe1a06001, 0xe3a04051, 0xe3a05052, 0xe5905000, // ldr r5,[r0]
                        0xe5865000, 0xe5864004, 0xe8bd4070, Return};
    memcpy(code, body, sizeof(body));
    Publish(16);
    faultPc = u32(code + 4);
    faults = 0;
    patch = true;
    result[0] = result[1] = 0;
    const TInt err = User::SetExceptionHandler(Handler, 0xffffffff);
    Log("%s: handler set, error %d, pc %08x", name, err, faultPc);
    Call(code, address, u32(result));
    Log("%s: went on, faults %u, slot %u, r5=%08x r4=%08x", name, faults, slot, result[0], result[1]);
    if (faults) {
        const u32 start = Now();
        for (int i = 0; i < 1000; ++i)
            Call(code, address, u32(result));
        Log("%s: %u ns each", name, Now() - start);
    }
}
void Dump() {
    for (u32 i = 0; i < 96 && faults; i += 8)
        Log("  %2u: %08x %08x %08x %08x %08x %08x %08x %08x", i, dump[i], dump[i + 1], dump[i + 2], dump[i + 3],
            dump[i + 4], dump[i + 5], dump[i + 6], dump[i + 7]);
}

TInt Entry(TAny *test) {
    reinterpret_cast<void (*)()>(test)();
    return KErrNone;
}
void Guarded(const char *name, void (*test)()) {
    Log("begin %s", name);
    RThread thread;
    static int number;
    TBuf<16> id;
    id.Format(_L("probe%d"), ++number);
    if (thread.Create(id, Entry, 0x8000, nullptr, reinterpret_cast<TAny *>(test))) {
        Log("no thread");
        return;
    }
    TRequestStatus done;
    thread.Logon(done);
    thread.Resume();
    User::WaitForRequest(done);
    char category[17] = {};
    if (thread.ExitType() == EExitPanic) {
        const TExitCategoryName text = thread.ExitCategory();
        for (int i = 0; i < std::min<int>(16, text.Length()); ++i)
            category[i] = char(text[i]);
    }
    Log("end %s: type %d reason %d %s", name, thread.ExitType(), thread.ExitReason(), category);
    thread.Close();
}
int Main() {
    if (fs.Connect() || fs.ShareAuto())
        return KErrAccessDenied;
    belle::paths::Open(fs);
    if (report.Replace(fs, belle::paths::Data(_L("cpuprobe.txt")), EFileWrite))
        return KErrAccessDenied;
    User::InfoPrint(_L("CPU probe: about 30 seconds"));
    if (codeChunk.CreateLocalCode(CodeBytes, CodeBytes) || dataChunk.CreateDisconnectedLocal(0, DataBytes, DataBytes * 2)) {
        Log("no memory");
        return KErrNoMemory;
    }
    code = reinterpret_cast<u32 *>(codeChunk.Base());
    data = reinterpret_cast<u32 *>(dataChunk.Base());
    memset(data, 0, DataBytes);
    Guarded("clock", Clock);
    Guarded("loads", Loads);
    Guarded("streams", Streams);
    data[0] = 0x44332211;
    data[1] = 0x88776655;
    faults = 0;
    Guarded("unaligned load", [] { Fault(u32(data) + 1, "unaligned"); });
    Dump();
    faults = 0;
    Guarded("load without memory", [] { Fault(u32(data) + DataBytes, "missing"); });
    Dump();
    Guarded("blocks", [] { Prefetch(0); });
#ifndef PROBE_EMULATOR // which has no CP15 cache operations
    Guarded("prefetch one line", [] { Prefetch(1); });
    Guarded("prefetch three lines", [] { Prefetch(2); });
    Guarded("prefetch a range", [] { Prefetch(3); });
#endif
    Guarded("prefetch data", [] { Prefetch(4); });
    Guarded("fetches", Fetches);
    Log("finished");
    report.Close();
    User::InfoPrint(_L("CPU probe finished"));
    User::After(3000000);
    return 0;
}
} // namespace
int main() { return Main(); }
