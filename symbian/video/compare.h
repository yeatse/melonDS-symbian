// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>

namespace belle {
// Aligned DS buffers are whole groups of eight pixels. Avoid the bytewise
// Open C memcmp and leave the first unequal group as soon as it is found.
inline bool EqualPixels(const void *a, const void *b, unsigned count) {
    const auto *p = static_cast<const std::uint32_t *>(a);
    const auto *q = static_cast<const std::uint32_t *>(b);
    do {
        const auto lo = (p[0] ^ q[0]) | (p[1] ^ q[1]) | (p[2] ^ q[2]) | (p[3] ^ q[3]);
        const auto hi = (p[4] ^ q[4]) | (p[5] ^ q[5]) | (p[6] ^ q[6]) | (p[7] ^ q[7]);
        if (lo | hi) return false;
        p += 8;
        q += 8;
    } while ((count -= 8));
    return true;
}
// The SDK runtime's memcmp compares byte by byte. Equality of aligned
// words, without an ordering, for opcodes and register snapshots.
using AliasWord = std::uint32_t __attribute__((may_alias));
inline bool EqualWords(const void *a, const void *b, unsigned words) {
    const auto *p = static_cast<const AliasWord *>(a);
    const auto *q = static_cast<const AliasWord *>(b);
    std::uint32_t diff = 0;
    for (unsigned i = 0; i < words; ++i)
        diff |= p[i] ^ q[i];
    return !diff;
}
template <class T> inline bool EqualWords(const T &a, const T &b) {
    static_assert(sizeof(T) % 4 == 0 && alignof(T) >= 4);
    return EqualWords(&a, &b, sizeof(T) / 4);
}
} // namespace belle
