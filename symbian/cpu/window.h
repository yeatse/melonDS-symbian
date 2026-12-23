// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "types.h"

// Memory of the guest at a fixed distance from its guest address, so that
// translated code loads with [r2, address] and without a look at a table. Each
// CPU has a window of its own:
//   ARM9: main RAM and the DTCM, where nearly all of its loads go. A DTCM on
//         top of main RAM leaves a hole there and is shown FarBytes further
//         on, where loads that look like stack accesses go.
//   ARM7: its own memory and the shared memory when it owns all of that
// Everything else in the window is reserved address space without memory. A
// load there faults, and the recompiler gives this place slower code. Mirrors
// have no memory either.
//
// Stores need a table, which also knows the pages with translated code. The
// tables of a CPU end where its window starts, see WriteEntry.
namespace belle::window {
using namespace melonDS;

constexpr u32 TableBytes = 4u << 20; // one word for each page of 4 KB
constexpr u32 RAMStart = 0x02000000, RAMBytes = 0x00400000;
constexpr u32 FarBytes = 0x09000000; // must be an immediate of ADD
// Guest addresses in a window. No device lies behind 0x0b000000, only the ARM9 BIOS.
constexpr u32 Span = RAMStart + FarBytes + RAMBytes;

// Host address of guest address 0. A constant for each CPU after Open.
u8 *Base(u32 cpu);
bool Open();
void Close();

u8 *MainRAM();
u8 *SharedWRAM();
u8 *ARM7WRAM();
u8 *DTCM();
// Moves the DTCM to its place for this guest address, or out of the way when
// it is off or cannot be shown. Returns the new address.
u8 *PlaceDTCM(u32 base, u32 size);
// The window has a hole where the DTCM hides main RAM.
bool Hole();
// Something other than the ARM9 needs the RAM in the hole. Fills it and
// returns true if the host address lies there.
bool FillHole(u32 host);

// Word offsets from the start of the window to the entries of a page, as in
// "mvn r1, address, lsr #12"
constexpr s32 WriteEntry(u32 page) { return -1 - s32(page); }
constexpr s32 ReadEntry(u32 page) { return -1 - s32(page) - s32(TableBytes / 4); }
} // namespace belle::window
