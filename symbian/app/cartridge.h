// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "NDSCart.h"
#include "Platform.h"
#include <algorithm>
#include <cstring>

namespace belle {
using namespace melonDS;

// File::Read(offset, buffer, count) must return false on a short read.
// A 32 KiB fetch covers eight card pages and 64 typical 512-byte transfers.
template <class File> class Cartridge final : public NDSCart::ROMReader {
    static constexpr u32 Block = 32768, Slots = 64;
    u32 tags[Slots]{};
    alignas(8) u8 cache[Slots][Block];
    u32 length = 0;

public:
    File file;
    u32 misses = 0;
    bool failed = false;

    const u8* Page(u32 offset) override {
        const u32 base = offset & ~(Block - 1);
        const u32 index = (base / Block) % Slots;
        u8* data = cache[index];
        if (tags[index] != base + 1) {
            ++misses;
            const u32 count = base < length ? std::min(length - base, Block) : 0;
            if (count && !file.Read(base, data, count)) {
                failed = true;
                Platform::Log(Platform::Error, "ROM read failed at %08x", base);
                memset(data, 0, count);
            }
            if (count != Block) memset(data + count, 0, Block - count);
            tags[index] = base + 1;
        }
        return data + (offset - base);
    }

    static std::unique_ptr<NDSCart::CartCommon> Load(std::unique_ptr<Cartridge> source, u32 size) {
        if (size < 65536 || size > 512 * 1024 * 1024) return {};
        NDSHeader h{};
        if (!source->file.Read(0, &h, sizeof(h))) return {};
        auto valid = [size](u32 pos, u32 len) {
            return pos >= 512 && pos <= size && len <= size - pos && !(pos & 3);
        };
        if (!valid(h.ARM9ROMOffset, h.ARM9Size) || !valid(h.ARM7ROMOffset, h.ARM7Size)) return {};
        u32 end = std::max({65536u, h.ARM9ROMOffset + h.ARM9Size, h.ARM7ROMOffset + h.ARM7Size});
        if (end > 16 * 1024 * 1024) return {};
        source->length = size;
        source->ResidentSize = (end + 4095) & ~4095u;
        auto prefix = std::make_unique<u8[]>(source->ResidentSize);
        if (!source->file.Read(0, prefix.get(), std::min(size, source->ResidentSize))) return {};
        u32 capacity = 65536;
        while (capacity < size)
            capacity *= 2;
        NDSCart::NDSCartArgs args;
        args.Reader = std::move(source);
        return NDSCart::ParseROM(std::move(prefix), capacity, nullptr, std::move(args));
    }
};
} // namespace belle
