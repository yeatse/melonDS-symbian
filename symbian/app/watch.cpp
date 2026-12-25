// SPDX-License-Identifier: GPL-3.0-or-later
#include "watch.h"
#ifdef MELONDS_DIAGNOSTICS
#include "paths.h"
#include "profile.h"
#include "../video/guard.h"
#include <cstdio>
#include <cstring>
#include <e32debug.h>
#include <f32file.h>
#include <hal.h>
#include <mimalloc.h>

// The allocator of the SDK
extern "C" unsigned int SymbianRuntimeMimallocReservedBytes();
extern "C" unsigned int SymbianRuntimeMimallocChunkBytes();
extern "C" unsigned int SymbianRuntimeMimallocChunkCount();

namespace belle::watch {
namespace {
struct Watched {
    const char *name;
    TThreadId id;
    bool main;
};

// The files of the log belong to the main thread, which is gone.
void Append(const char *text) {
    RDebug::Printf("melonDS %s", text);
    RFs fs;
    if (fs.Connect() != KErrNone)
        return;
    RFile file;
    if (file.Open(fs, paths::Data(_L("log.txt")), EFileWrite | EFileShareAny) == KErrNone) {
        TInt end = 0;
        file.Seek(ESeekEnd, end);
        file.Write(TPtrC8(reinterpret_cast<const TUint8 *>(text)));
        file.Write(_L8("\n"));
        file.Flush();
        file.Close();
    }
    fs.Close();
}

TInt Wait(TAny *ptr) {
    const Watched target = *static_cast<Watched *>(ptr);
    delete static_cast<Watched *>(ptr);
    RThread thread;
    if (thread.Open(target.id) != KErrNone)
        return KErrGeneral;
    TRequestStatus status;
    thread.Logon(status);
    User::WaitForRequest(status);
    const TExitType type = thread.ExitType();
    const TInt reason = thread.ExitReason();
    if (type == EExitPanic || reason) {
        TBuf8<KMaxExitCategoryName + 1> category;
        category.Copy(thread.ExitCategory());
        char line[160];
        snprintf(line, sizeof(line), "thread %s ended: %s %s %d, f=%u in %s", target.name,
                 type == EExitPanic ? "panic" : "exit", category.PtrZ(), reason, unsigned(profile::frame), guard::Place());
        Append(line);
    }
    thread.Close();
    if (target.main)
        RProcess().Kill(reason);
    return KErrNone;
}
// Words of the stack that may be return addresses, as offsets in the program
void Calls(TUint32 sp) {
    TProcessMemoryInfo info{};
    RProcess().GetMemoryInfo(info);
    TThreadStackInfo stack;
    if (RThread().StackInfo(stack) != KErrNone)
        return;
    char line[300] = "calls";
    int length = 5;
    for (const TUint32 *p = reinterpret_cast<const TUint32 *>(sp & ~3u);
         TLinAddr(p) >= stack.iLimit && TLinAddr(p) < stack.iBase && length < 280; ++p)
        if (*p - info.iCodeBase < TUint32(info.iCodeSize))
            length += snprintf(line + length, sizeof(line) - length, " %x", unsigned(*p - info.iCodeBase));
    guard::Log("%s", line);
}
} // namespace

void Thread(const char *name, TThreadId id, bool main) {
    RThread thread;
    if (thread.Create(KNullDesC, Wait, 0x3000, nullptr, new Watched{name, id, main}) != KErrNone)
        return;
    thread.SetPriority(EPriorityMuchMore);
    thread.Resume();
    thread.Close();
    // Else the process ends before the other thread gets to run.
    if (main)
        User::SetCritical(User::ENotCritical);
}

void Fault(TUint32 type, TUint32 address, const TUint32 *r) {
    TProcessMemoryInfo info{};
    RProcess().GetMemoryInfo(info);
    guard::Log("fault type=%u address=%08x pc=%08x lr=%08x sp=%08x code=%08x+%x f=%u in %s", unsigned(type),
               unsigned(address), unsigned(r[15]), unsigned(r[14]), unsigned(r[13]), unsigned(info.iCodeBase),
               unsigned(info.iCodeSize), unsigned(profile::frame), guard::Place());
    guard::Log("fault r0-r12 %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x", unsigned(r[0]),
               unsigned(r[1]), unsigned(r[2]), unsigned(r[3]), unsigned(r[4]), unsigned(r[5]), unsigned(r[6]),
               unsigned(r[7]), unsigned(r[8]), unsigned(r[9]), unsigned(r[10]), unsigned(r[11]), unsigned(r[12]));
    Calls(r[13]);
}

void Allocations() {
    mi_option_enable(mi_option_show_errors);
    mi_register_output(
        [](const char *text, void *) {
            char line[200];
            snprintf(line, sizeof(line), "allocator: %s", text);
            if (char *end = strpbrk(line, "\r\n"))
                *end = 0;
            // The main thread owns the files of the log.
            RDebug::Printf("melonDS %s", line);
        },
        nullptr);
    mi_register_error(
        [](int error, void *) {
            TUint32 here;
            guard::Log("allocation failed: %d, f=%u in %s", error, unsigned(profile::frame), guard::Place());
            Memory(true);
            Calls(TUint32(&here));
        },
        nullptr);
}

void Memory(bool always) {
    static unsigned last;
    const unsigned used = SymbianRuntimeMimallocChunkBytes() >> 10;
    if (!always && used - last + 1024 < 2048)
        return;
    last = used;
    TInt spare = 0, largest = 0;
    HAL::Get(HAL::EMemoryRAMFree, spare);
    User::Heap().Available(largest);
    char line[160];
    snprintf(line, sizeof(line), "memory: %u KB in %u chunks of %u KB, native heap %d KB, free in the phone %d KB",
             used, SymbianRuntimeMimallocChunkCount(),
             SymbianRuntimeMimallocReservedBytes() >> 10, User::Heap().Size() >> 10, spare >> 10);
    // After a failed allocation this can be any thread, and the last line.
    (always ? guard::Log : guard::Note)("%s", line);
}
} // namespace belle::watch
#endif
