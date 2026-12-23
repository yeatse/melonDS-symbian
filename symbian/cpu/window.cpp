// SPDX-License-Identifier: GPL-3.0-or-later
#include "window.h"
#include "NDS.h"
#include <cstring>
#include <e32std.h>

namespace belle::window {
namespace {
constexpr u32 Half = 2 * TableBytes + Span; // tables, then the window
constexpr u32 SharedStart = 0x037f8000, ARM7Start = 0x03800000;
constexpr u32 Parked = 2 * Half; // the DTCM while no window shows it
constexpr u32 Hidden = Parked + DTCMPhysicalSize; // the RAM of the hole
constexpr u32 HoleMax = 0x10000, Total = Hidden + HoleMax;

RChunk chunk;
u8 *start;
u32 dtcm; // offset in the chunk
u32 hole, holeBytes;

constexpr u32 Offset(u32 cpu, u32 addr) { return cpu * Half + 2 * TableBytes + addr; }
bool Commit(u32 offset, u32 bytes) {
    if (chunk.Commit(offset, bytes) != KErrNone)
        return false;
    memset(start + offset, 0, bytes);
    return true;
}
} // namespace

bool Open() {
    Close();
    if (chunk.CreateDisconnectedLocal(0, 0, Total) != KErrNone)
        return false;
    start = chunk.Base();
    dtcm = Parked;
    holeBytes = 0;
    if (Commit(0, 2 * TableBytes) && Commit(Half, 2 * TableBytes) && Commit(Offset(0, RAMStart), RAMBytes) &&
        Commit(Offset(1, SharedStart), SharedWRAMSize) && Commit(Offset(1, ARM7Start), ARM7WRAMSize) &&
        Commit(Parked, DTCMPhysicalSize + HoleMax))
        return true;
    Close();
    return false;
}
void Close() {
    if (start)
        chunk.Close();
    start = nullptr;
}

u8 *Base(u32 cpu) { return start + Offset(cpu, 0); }
u8 *MainRAM() { return start + Offset(0, RAMStart); }
u8 *SharedWRAM() { return start + Offset(1, SharedStart); }
u8 *ARM7WRAM() { return start + Offset(1, ARM7Start); }
u8 *DTCM() { return start + dtcm; }

u8 *PlaceDTCM(u32 base, u32 size) {
    const bool inside = size && size <= HoleMax && base >= RAMStart && base + size <= RAMStart + RAMBytes;
    const bool shown = size >= DTCMPhysicalSize && base >= RAMStart + RAMBytes && base < RAMStart + FarBytes;
    const u32 to = inside && size >= DTCMPhysicalSize ? Offset(0, base + FarBytes) : shown ? Offset(0, base) : Parked;
    if (to != dtcm && (to == Parked || chunk.Commit(to, DTCMPhysicalSize) == KErrNone)) {
        memcpy(start + to, start + dtcm, DTCMPhysicalSize);
        if (dtcm != Parked)
            chunk.Decommit(dtcm, DTCMPhysicalSize);
        dtcm = to;
    }
    FillHole(u32(start + hole));
    if (inside) {
        hole = Offset(0, base);
        holeBytes = size;
        memcpy(start + Hidden, start + hole, size);
        chunk.Decommit(hole, size);
    }
    return DTCM();
}
bool Hole() { return holeBytes; }
bool FillHole(u32 host) {
    if (host - u32(start + hole) >= holeBytes)
        return false;
    if (chunk.Commit(hole, holeBytes) != KErrNone)
        return false;
    memcpy(start + hole, start + Hidden, holeBytes);
    holeBytes = 0;
    return true;
}
} // namespace belle::window

melonDS::ARMJIT_Memory::ARMJIT_Memory(NDS &) {
    if (!belle::window::Open())
        User::Panic(_L("melonDS memory"), KErrNoMemory);
}
