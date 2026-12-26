// SPDX-License-Identifier: GPL-3.0-or-later
// Compare the paged cartridge with melonDS's normal in-memory implementation.
// The fixture is synthetic. No BIOS, game image or save file is required.
#include "NDS.h"
#include "Args.h"
#include "../app/cartridge.h"
#include "../app/metadata.h"
#include "../app/layout.h"
#include "ARMInterpreter.h"
#include <string_view>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {
using namespace melonDS;
void require(bool ok, const char* what) {
    if (!ok) {
        fprintf(stderr, "Failed: %s\n", what);
        std::exit(1);
    }
}

struct File {
    const std::vector<u8>* data;
    bool fail = false;
    bool Read(u32 offset, void* dest, u32 count) {
        if (fail || offset > data->size() || count > data->size() - offset) return false;
        memcpy(dest, data->data() + offset, count);
        return true;
    }
};
using Card = belle::Cartridge<File>;

void checkPortrait() {
    using namespace belle::layout;
    for (int i = 0; i < 4; ++i) {
        const bool landscape = i & 1, swapped = i & 2;
        const Point size = Size(landscape);
        const Rect upper = Screen(false, landscape, swapped), lower = Screen(true, landscape, swapped);
        // Only landscape swaps them. The large one is in the middle there.
        const Rect& large = landscape && swapped ? lower : upper;
        const Rect& small = landscape && swapped ? upper : lower;
        require(large.w > small.w, "the large screen");
        require(large.y == 0 && large.x * 2 + large.w == size.x &&
                (landscape ? large.h == size.y : large.w == size.x), "the large screen fills one side");
        require(landscape || (small.y == large.h && small.x * 2 + small.w == size.x), "screens touch in portrait");
        for (const Rect& r : {upper, lower}) {
            require(r.w * 3 == r.h * 4 && r.x >= 0 && r.x + r.w <= size.x && r.y + r.h <= size.y, "4:3 screens");
            require(landscape || (OnPad(r.x, r.y, false).x < 0 && OnPad(r.x + r.w - 1, r.y + r.h - 1, false).x < 0),
                    "clear of the keys");
        }
        // The center of a pixel of the small screen lies between two of the DS
        require(lower.Stylus(lower.x, lower.y).x <= 1 &&
                lower.Stylus(lower.x + lower.w - 1, lower.y).x == 255 &&
                lower.Stylus(lower.x, lower.y + lower.h - 1).y >= 190, "stylus extremes");
        const Point outside = lower.Stylus(lower.x - 30, 10000);
        require(outside.x == 0 && outside.y == 191, "a stroke that slid off stays on the edge");
    }
    require(OnPad(0, 0, true).x == 0 && OnPad(Height - 1, 0, true).x == PadSize(true).x - 1 &&
            OnPad(0, Height - 1, false).y == PadSize(false).y - 1, "corners of the pad");
    // The picture has the shape of the window, of any size
    for (int y = 0; y < Height; ++y)
        for (int x = 0; x < Width; ++x) {
            const Point p = FromWindow(x, y, Width, Height), l = FromWindow(y, x, Height, Width),
                        half = FromWindow(x / 2, y / 2, Width / 2, Height / 2);
            require(p.x == x && p.y == y && l.x == y && l.y == x, "surface input");
            require(half.x == x / 2 * 2 && half.y == y / 2 * 2, "surface input of a smaller window");
        }
    require(FromWindow(-1, 0, Width, Height).x < 0 && FromWindow(0, Width, Height, Width).x < 0, "outside");
}

void checkBanner() {
    std::vector<u8> rom(0x200 + 0xa40);
    File file{&rom};
    memcpy(rom.data(), "CARD NAME   ABCD", 16);
    rom[0x69] = 2;
    auto* banner = rom.data() + 0x200;
    banner[0] = 3;
    banner[1] = 1;
    banner[0x20] = 0x21;
    banner[0x20 + 32 * 5] = 0x01;
    banner[0x222] = 31;
    banner[0x225] = 0x7c;
    constexpr char16_t en[] = u"Title";
    constexpr char16_t zh[] = u"测试\n标题";
    memcpy(banner + 0x340, en, sizeof(en));
    memcpy(banner + 0x840, zh, sizeof(zh));
    auto read = [&] {
        belle::Metadata meta;
        require(meta.Read(file, rom.size()), "read metadata");
        return meta;
    };
    const auto m = read();
    require(m.code == 0x44434241 && !strcmp(m.id, "ABCD"), "little-endian code");
    require(std::u16string_view(m.title) == en, "English title first");
    banner[0x340] = 0;
    require(std::u16string_view(read().title) == zh, "extended Chinese title");
    banner[0x340] = 'T';
    require(m.hasIcon && m.icon[0] == 0xff0000ff && m.icon[1] == 0xffff0000 && m.icon[2] == 0 &&
                m.icon[8 * 32 + 8] == m.icon[0],
            "4bpp tiled icon, transparent index and palette");
    banner[1] = 0;
    banner[0] = 1;
    require(std::u16string_view(read().title) == en, "original banner language bounds");
    rom.resize(0x200 + 0x83f);
    require(!read().hasIcon, "truncated banner");
    memset(rom.data() + 0x68, 255, 4);
    require(!read().hasIcon, "out-of-range banner");
    belle::Metadata bad;
    require(!bad.Read(file, 42), "short header");
}

void checkTransfers() {
    auto ds = std::make_unique<NDS>();
    ds->Reset();
    for (ARM* cpu : {static_cast<ARM*>(&ds->ARM9), static_cast<ARM*>(&ds->ARM7)}) {
        cpu->CPSR &= ~0x20u;
        cpu->R[15] = 0x02010008;
        if (cpu->Num) cpu->CodeCycles = 0x02010000 >> 15;
        else cpu->CodeCycles = 1;
        for (u32 base : {0x02002040u, 0x02000ff8u, 0x02001004u, 0x023ffff8u}) {
            for (unsigned mode = 0; mode < 4; ++mode) {
                const bool up = mode & 1, pre = mode & 2;
                const u32 start = (up ? base : base - 12) + (pre == up ? 4 : 0);
                const u32 end = up ? base + 12 : base - 12;
                constexpr u32 values[] = {0x12345678, 0xdeadbeef, 0x12340000};
                auto execute = [&](bool load) {
                    cpu->CurInstr = 0xe8240109 | (mode << 23) | (unsigned(load) << 20);
                    cpu->R[4] = base;
                    cpu->Cycles = 0;
                    ARMInterpreter::ARMInstrTable[(cpu->CurInstr >> 16) & 0xff0](cpu);
                    require(cpu->R[4] == end, "multiple transfer writeback");
                    require(cpu->DataRegion == start, "first bus access");
                };
                cpu->R[0] = values[0];
                cpu->R[3] = values[1];
                cpu->R[8] = values[2];
                execute(false);
                auto cycles = cpu->DataCycles;
                u32 ref[3]{};
                cpu->DataRead32(start, &ref[0]);
                cpu->DataRead32S(start + 4, &ref[1]);
                cpu->DataRead32S(start + 8, &ref[2]);
                require(!memcmp(values, ref, sizeof(ref)) && cycles == cpu->DataCycles,
                        "multiple store data and cycles");
                cpu->R[0] = cpu->R[3] = cpu->R[8] = 0;
                execute(true);
                require(cpu->R[0] == values[0] && cpu->R[3] == values[1] && cpu->R[8] == values[2] &&
                            cycles == cpu->DataCycles,
                        "multiple load data and cycles");
            }
        }
    }
}

void check(bool enhanced) {
    constexpr u32 length = 0x210123;
    std::vector<u8> data(length);
    NDSHeader header{};
    memcpy(header.GameCode, "TEST", 4);
    header.ARM9ROMOffset = 0x4000;
    header.ARM9Size = 0x1000;
    header.ARM7ROMOffset = 0x8000;
    header.ARM7Size = 0x2000;
    header.BannerOffset = 0x123000;
    if (enhanced) {
        header.UnitCode = 2;
        header.DSiRegionMask = static_cast<RegionMask>(1);
        header.DSiRegionStart = 5;
        header.DSiARM9iROMOffset = 0x18555;
        header.DSiARM9iSize = 0x3002;
        header.DSiARM7iROMOffset = 0x1FFF00;
        header.DSiARM7iSize = 0x8123;
    }
    memcpy(data.data(), &header, sizeof(header));
    for (u32 i = sizeof(header); i < length; ++i)
        data[i] = u8((i * 17) ^ (i >> 8) ^ (i >> 17));

    auto ds = std::make_unique<NDS>();
    auto source = std::make_unique<Card>();
    auto* cache = source.get();
    cache->file.data = &data;
    auto streamed = Card::Load(std::move(source), length);
    auto resident = NDSCart::ParseROM(data.data(), length);
    require(streamed && resident, "parse both carts");
    require(streamed->GetROMLength() == 0x400000 && cache->ResidentSize == 0x10000,
            "padded and resident sizes");
    require(!streamed->Banner(), "nonresident banner");
    require(streamed->Checksum() == resident->Checksum(), "checksums, including enhanced sections");

    for (auto* cart : {streamed.get(), resident.get()}) {
        cart->Reset();
        cart->SetResetState(false);
        cart->SetupDirectBoot("test.nds", *ds);
    }
    // Cover the prefix boundary, unaligned wrap within a card page,
    // evictions at the same cache index, zero padding and address masking.
    for (u32 address :
         {0x8000u, 0xfffdu, 0x10000u, 0x10fffu, 0x210000u, 0x10000u, 0x210121u, 0x310000u, 0x410002u}) {
        u8 command[8] = {0xb7, u8(address >> 24), u8(address >> 16), u8(address >> 8), u8(address)};
        streamed->ROMCommandStart(ds->NDSCartSlot, command);
        resident->ROMCommandStart(ds->NDSCartSlot, command);
        for (int i = 0; i < 1024; ++i)
            require(streamed->ROMCommandReceive() == resident->ROMCommandReceive(), "card page data");
    }
    require(!cache->failed && cache->misses > 1, "cache paging");
    cache->file.fail = true;
    require(cache->Page(0x1a0000)[0] == 0 && cache->failed, "I/O failure propagation");

    header.ARM7ROMOffset = 0xfffffffcu;
    memcpy(data.data(), &header, sizeof(header));
    auto invalid = std::make_unique<Card>();
    invalid->file.data = &data;
    require(!Card::Load(std::move(invalid), length), "overflowing boot region");
}
} // namespace
int main() {
    checkPortrait();
    checkBanner();
    checkTransfers();
    check(false);
    check(true);
}
