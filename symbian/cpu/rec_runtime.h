// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "types.h"

namespace melonDS {
class ARMv4;
class ARMv5;
} // namespace melonDS

namespace belle::rec {
bool Start();
void Stop();
void Log(melonDS::u32 frame); // print and clear the counters
void Map(); // development builds: print where every block lies
// Run until the current target of the CPU is reached.
void Run(melonDS::ARMv5 &cpu);
void Run(melonDS::ARMv4 &cpu);
// Guest code in the marked granules of a physical page was overwritten.
void Overwrite(unsigned page, melonDS::u32 granules);
extern bool active;

struct Stats {
    melonDS::u32 entries, compiled, instructions, words, linked, lookups, interpreted, idle, slices;
    melonDS::u32 control, loads, stores, multiple, special, patched, fills, killed, flushed, irqs, cuts;
};
extern Stats stats[2];
} // namespace belle::rec
