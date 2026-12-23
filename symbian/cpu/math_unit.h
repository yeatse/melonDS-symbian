// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "types.h"

namespace belle::math_unit {
using namespace melonDS;
// ARM11 has VFPv2 and UMULL. Split the conversion to avoid a soft
// 64-bit conversion helper. The candidate may round across a boundary,
// so only an integer product and remainder determine the final result.
inline double Magnitude(u64 v) {
    return double(u32(v >> 32)) * 4294967296.0 + double(u32(v));
}
inline u32 Root(u64 v) {
    const double estimate = __builtin_sqrt(Magnitude(v));
    u32 n = estimate >= 4294967296.0 ? 0xffffffffu : u32(estimate);
    const u64 square = u64(n) * n;
    if (square > v)
        return n - 1;
    // (n+1)^2 - n^2. This also covers n == UINT32_MAX.
    return n + (v - square > 2ull * n);
}
// The caller handles divide-by-zero and signed overflow. A 32-bit
// absolute quotient is sufficient on this fast path. Even for a rounded
// binary64 numerator the estimated quotient differs by less than one.
inline bool Divide(s64 num, s32 den, s64 &quotient, s64 &remainder) {
    const u64 a = num < 0 ? 0 - u64(num) : u64(num);
    const u32 b = den < 0 ? 0 - u32(den) : u32(den);
    if ((a >> 32) >= b)
        return false;
    const double estimate = Magnitude(a) / double(b);
    u32 q = estimate >= 4294967296.0 ? 0xffffffffu : u32(estimate);
    u64 product = u64(q) * b;
    if (product > a) {
        --q;
        product -= b;
    } else if (a - product >= b) {
        ++q;
        product += b;
    }
    quotient = (num < 0) != (den < 0) ? -s64(q) : s64(q);
    remainder = num < 0 ? -s64(a - product) : s64(a - product);
    return true;
}
// 64-bit divisor (DIVCNT mode 2). A divisor of at least 2^31 leaves a
// quotient below 2^32 for any 64-bit numerator; smaller ones go through
// Divide. Both binary64 operands round by at most 2^-53, so the estimate
// is within one of the quotient.
inline bool Divide64(s64 num, s64 den, s64 &quotient, s64 &remainder) {
    if (den == s64(s32(den)))
        return Divide(num, s32(den), quotient, remainder);
    const u64 a = num < 0 ? 0 - u64(num) : u64(num);
    const u64 b = den < 0 ? 0 - u64(den) : u64(den);
    // Keep q * b within 64 bits for a candidate one above the quotient.
    if ((a >> 32) >= b || (b >> 62))
        return false;
    const double estimate = Magnitude(a) / Magnitude(b);
    u32 q = estimate >= 4294967296.0 ? 0xffffffffu : u32(estimate);
    u64 product = u64(q) * b;
    if (product > a) {
        --q;
        product -= b;
    } else if (a - product >= b) {
        ++q;
        product += b;
    }
    quotient = (num < 0) != (den < 0) ? -s64(q) : s64(q);
    remainder = num < 0 ? -s64(a - product) : s64(a - product);
    return true;
}
} // namespace belle::math_unit
