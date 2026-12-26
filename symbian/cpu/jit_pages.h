// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "types.h"
#include <cstdint>

namespace belle::jit {
using namespace melonDS;

// Both CPUs, DMA and native stores address the same backing page. The
// notebook is indexed by offset in the physical allocation, never by guest
// virtual page. Multiple writes coalesce until a fetch observes the page.
struct CodePage {
    // Somebody relies on the contents of a watched page. The first store ends
    // that and changes the serial number.
    u32 watched, serial;
    u32 code; // one bit for each 128 bytes that hold translated code
};
struct CodePages {
    CodePage main[4096], arm7[16], shared[8], itcm[8];
    CodePage bios7[4], bios9;
    template <class DS> CodePage *Locate(DS &ds, const void *p) {
        const auto q = reinterpret_cast<uintptr_t>(p);
        const auto m = q - reinterpret_cast<uintptr_t>(ds.MainRAM);
        if (m <= ds.MainRAMMask)
            return &main[m >> 12];
        const auto w = q - reinterpret_cast<uintptr_t>(ds.ARM7WRAM);
        if (w < 65536)
            return &arm7[w >> 12];
        const auto s = q - reinterpret_cast<uintptr_t>(ds.SharedWRAM);
        if (s < 32768)
            return &shared[s >> 12];
        const auto i = q - reinterpret_cast<uintptr_t>(ds.ARM9.ITCM);
        if (i < 32768)
            return &itcm[i >> 12];
        // BIOS writes can only replace the whole image. SetARM*BIOS
        // retires these mappings through the corresponding generation.
        const auto r = q - reinterpret_cast<uintptr_t>(ds.GetARM7BIOS().data());
        if (r < 16384)
            return &bios7[r >> 12];
        if (q - reinterpret_cast<uintptr_t>(ds.GetARM9BIOS().data()) < 4096)
            return &bios9;
        return nullptr; // DTCM cannot be a code fetch
    }
};
extern CodePages pages;
// Counts the changes of each CPU's memory map: timing, protection, TCMs and
// whole images. The recompiler drops its page tables when it moves.
extern u32 generation[2];
} // namespace belle::jit
namespace melonDS { class ARMv5; }
namespace belle::rec {
void Overwrite(unsigned page, melonDS::u32 granules);
void Watch(unsigned page);
void Unwatch(unsigned page);
// Cycles that the ARM9 would spend on this interrupt now without any effect,
// or 0 if its handler would do something.
melonDS::u32 Unmoved(melonDS::ARMv5 &cpu, melonDS::u32 irq);
// Whether the ARM9 sleeps in the BIOS and would go on sleeping after this
// interrupt, whose handler only adds "step" to a word. Returns the word.
melonDS::u32 *Counting(melonDS::ARMv5 &cpu, melonDS::u32 irq, melonDS::u32 &step);
}
namespace belle::jit {
// Every store of the core to memory that can hold code ends up here.
inline void Touch(CodePage &page, u32 addr, u32 bytes = 4) {
    if (__builtin_expect(page.watched, 0))
        rec::Unwatch(&page - reinterpret_cast<CodePage *>(&pages));
    if (__builtin_expect(page.code, 0)) {
        const u32 first = (addr & 4095) >> 7, end = ((addr & 4095) + bytes - 1) >> 7, last = end < 32 ? end : 31;
        const u32 mask = (~0u << first) & (~0u >> (31 - last));
        if (page.code & mask)
            rec::Overwrite(&page - reinterpret_cast<CodePage *>(&pages), mask);
    }
}
// The serial numbers of the pages behind some words of main RAM, which are
// watched from now on if "watch" is set. Zero if they lie elsewhere.
template <class DS> u32 Stamp(DS &ds, const u32 *words, u32 count, bool watch) {
    const auto at = reinterpret_cast<uintptr_t>(words) - reinterpret_cast<uintptr_t>(ds.MainRAM);
    if (at > ds.MainRAMMask)
        return 0;
    u32 sum = 1;
    for (u32 n = at >> 12, last = (at + 4 * count - 1) >> 12; n <= last; ++n) {
        if (watch && !pages.main[n].watched)
            rec::Watch(n);
        sum += pages.main[n].serial;
    }
    return sum;
}
} // namespace belle::jit
