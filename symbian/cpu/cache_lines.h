// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>

namespace belle {
// Prepares memory that is about to be written in small pieces and holds nothing
// of value: stores whatever the registers hold to each line of the cache that
// starts in [from, to). A line that is written in one go need not be read first.
// In pieces it takes the phone 280 ns instead of 35. Up to 31 bytes behind the
// end change as well.
inline void OpenLines(void *from, const void *to) {
#if defined(__arm__) && !defined(__thumb__)
    for (uintptr_t line = (uintptr_t(from) + 31) & ~31; line < uintptr_t(to); line += 32)
        asm volatile("stmia %0, {r3-r10}" ::"r"(line) : "memory");
#endif
}
} // namespace belle
