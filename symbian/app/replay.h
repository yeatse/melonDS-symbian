// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "CRC32.h"
#include <cstdint>

namespace belle {
// Optional regression input, little-endian. No cart data or emulator state.
// Both drivers start at power-on with a blank save and the same RTC.
struct Recording {
    static constexpr std::uint32_t Magic = 0x3153444d; // MDS1
    static constexpr unsigned MaxFrames = 256 * 1024;
    std::uint32_t magic = Magic, gameCode = 0, count = 0, checksum = 0;
};
struct Controller {
    std::uint16_t buttons = 0;
    std::uint8_t x = 0, y = 255;
};
static_assert(sizeof(Recording) == 16 && sizeof(Controller) == 4);

inline std::uint32_t ScreenCRC(const void* top, const void* bottom) {
    using namespace melonDS;
    u32 crc = 0;
    u32 row[256];
    for (const void* src : {top, bottom}) {
        const auto* pixels = static_cast<const u32*>(src);
        for (unsigned y = 0; y < 192; y++) {
            for (auto& color : row) {
                const u32 p = *pixels++;
#ifdef __SYMBIAN32__
                color = p & 0x3f3f3f;
#else
                // Reverse SoftRenderer::ExpandColor's BGRA presentation.
                color = ((p >> 18) & 63) | ((p >> 2) & 0x3f00) | ((p << 14) & 0x3f0000);
#endif
            }
            crc = CRC32(reinterpret_cast<const u8*>(row), sizeof(row), crc);
        }
    }
    return crc;
}
} // namespace belle
