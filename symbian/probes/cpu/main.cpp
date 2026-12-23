// SPDX-License-Identifier: GPL-3.0-or-later
// Measures the memory system of the phone's ARM11 and what a program may do
// there: caches with and without a busy GPU, the clock, handlers for faults,
// large chunks. gl.h adds the cost of vertices that the GPU transforms.
// Everything risky runs in a thread of its own after a line in the report, so
// the report tells what stopped it. The screen is blue, and green at the end.
#include "paths.h"
#include <GLES2/gl2.h>
#include "symbian/api/display/gles_window_context.h"
#include "symbian/api/display/window_surface.h"
#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <e32debug.h>
#include <e32std.h>
#include <f32file.h>
#include <hal.h>
#include <memory>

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
// The system may raise the clock only for a program that keeps the CPU busy.
void Sustained() {
    for (u32 i = 0; i < 1024; ++i)
        code[i] = 0xe2800001;
    code[1024] = Return;
    Publish(1025);
    const u32 begin = Now();
    for (int round = 0; round < 12; ++round) {
        const u32 start = Now();
        u32 calls = 0, end;
        do {
            for (int i = 0; i < 64; ++i)
                Call(code);
            calls += 64;
            end = Now();
        } while (end - start < 250000);
        Log("clock after %u ms: one add %u ps", (start - begin) / 1000,
            u32(std::uint64_t(end - start) * 1000000 / (std::uint64_t(calls) * 1024)));
    }
}
void Loads() {
    for (const bool random : {false, true})
        for (u32 kb = 32; kb <= 1024; kb *= 2) {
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
#include "gl.h"
// --- faults ---------------------------------------------------------------
u32 faultPc, faults, slot;
u32 dump[96];
bool patch;
// The frames above the handler, which the compiler must not reason about.
inline u32 *Stack() {
    u32 *p;
    asm volatile("mov %0, sp" : "=r"(p) : : "memory");
    return p;
}
void Handler(TExcType type) {
    u32 *p = Stack();
    if (!faults++) {
        memcpy(dump, p, sizeof(dump));
        dump[0] = type;
        slot = 0;
        for (u32 i = 1; i < 96 && !slot; ++i)
            if (p[i] == faultPc)
                slot = i;
    }
    if (slot && patch)
        p[slot] += 4;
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
// Enters the program the way the kernel does after a fault, with a frame of
// its layout: shows that the startup code of the SDK hands it to the handler
// and restores what the handler left there. Needs no fault.
extern "C" int _E32Startup();
u32 synthetic[8];
extern "C" __attribute__((naked, noinline)) void Reenter(u32 *) {
    asm("stmfd sp!, {r4-r11, lr}\n"
        "mov r12, r0\n"
        "mov r1, sp\n"          // the stack to go back to
        "sub sp, sp, #84\n"
        "mov r2, #0\n str r2, [sp, #0]\n mov r2, #1\n str r2, [sp, #4]\n"
        "mov r2, #0\n str r2, [sp, #8]\n str r2, [sp, #12]\n"
        "mrs r2, cpsr\n orr r2, r2, #0x60000000\n str r2, [sp, #16]\n"
        "mov r2, #0x51\n str r2, [sp, #36]\n" // r4
        "mov r2, #0x52\n str r2, [sp, #40]\n" // r5
        "str r12, [sp, #44]\n"                 // r6
        "str r1, [sp, #72]\n"                  // r13
        "ldr r2, =0x12345678\n str r2, [sp, #80]\n" // pc, for the handler to replace
        "mov r4, #4\n"
        "b _E32Startup\n"
        ".global ProbeResume\nProbeResume:\n"
        "str r4, [r6]\n str r5, [r6, #4]\n mrs r0, cpsr\n str r0, [r6, #8]\n"
        "ldmfd sp!, {r4-r11, pc}\n .ltorg\n");
}
extern "C" void ProbeResume();
void SyntheticHandler(TExcType type) {
    u32 *p = Stack();
    synthetic[3] = type + 1;
    for (int i = 0; i < 96; ++i)
        if (p[i] == 0x12345678 && p[i - 11] == 0x51) {
            p[i] = u32(&ProbeResume);
            synthetic[4] = i;
            return;
        }
    User::Exit(78);
}
void Synthetic() {
    User::SetExceptionHandler(SyntheticHandler, 0xffffffff);
    Reenter(synthetic);
    Log("entry of the kernel: r4=%x r5=%x cpsr=%08x type %d slot %u", synthetic[0], synthetic[1], synthetic[2],
        int(synthetic[3]) - 1, synthetic[4]);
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
// The chunk that would hold the memory of the DS at its own addresses.
void Reserve() {
    for (const u32 mb : {64u, 128u, 160u, 256u, 384u, 512u}) {
        RChunk chunk;
        const TInt error = chunk.CreateDisconnectedLocal(0, 0, TInt(mb << 20));
        TInt at = 0, high = 0;
        if (!error) {
            at = chunk.Commit(0x02000000, 0x400000);
            high = chunk.Commit(TInt((mb << 20) - 0x10000), 0x8000);
            if (!at)
                memset(chunk.Base() + 0x02000000, 1, 0x400000);
        }
        Log("reserve %u MB: error %d, base %08x, commit %d %d", mb, error, error ? 0 : u32(chunk.Base()), at, high);
        chunk.Close();
    }
}
int Main() {
    if (fs.Connect() || fs.ShareAuto())
        return KErrAccessDenied;
    belle::paths::Open(fs);
    if (report.Replace(fs, belle::paths::Data(_L("cpuprobe2.txt")), EFileWrite))
        return KErrAccessDenied;
    if (codeChunk.CreateLocalCode(CodeBytes, CodeBytes) || dataChunk.CreateDisconnectedLocal(0, DataBytes, DataBytes * 2)) {
        Log("no memory");
        return KErrNoMemory;
    }
    code = reinterpret_cast<u32 *>(codeChunk.Base());
    data = reinterpret_cast<u32 *>(dataChunk.Base());
    memset(data, 0, DataBytes);
    const bool window = gl::Open();
    Guarded("clock", Clock);
    Guarded("sustained", Sustained);
    Guarded("loads", Loads);
    Guarded("reserve", Reserve);
    if (window)
        gl::Run();
    Guarded("synthetic fault", Synthetic);
    // Last, because they may end more than their thread.
    faults = 0;
    Guarded("load without memory", [] { Fault(u32(data) + DataBytes, "missing"); });
    Dump();
    faults = 0;
    Guarded("load of an odd address without memory", [] { Fault(u32(data) + DataBytes + 1, "odd"); });
    Dump();
    faults = 0;
    Guarded("load of a low address", [] { Fault(0x04000130, "low"); });
    Log("finished");
    report.Close();
    if (window)
        gl::Finish();
    return 0;
}
} // namespace
int main() { return Main(); }
