// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <cstddef>
#include <algorithm>

namespace belle {
struct Metadata {
    using Byte = std::uint8_t;
    using Word = std::uint32_t;
    Word code = 0;
    char id[5]{}, header[13]{};
    char16_t title[129]{};
    Word icon[32 * 32]{};
    bool hasIcon = false;

    static Word Read16(const Byte *p) { return p[0] | (p[1] << 8); }
    static Word Read32(const Byte *p) { return Read16(p) | (Read16(p + 2) << 16); }

    template <class File> bool Read(File &file, Word size) {
        Byte buf[0xa40];
        if (size < 0x200 || !file.Read(0, buf, 0x70)) return false;
        auto printable = [](Byte c) { return char(c >= 32 && c < 127 ? c : ' '); };
        for (int i = 0; i < 12; ++i)
            header[i] = printable(buf[i]);
        for (int i = 0; i < 4; ++i)
            id[i] = printable(buf[12 + i]);
        code = Read32(buf + 12);
        Word offset = Read32(buf + 0x68);
        if (offset < 0x200 || offset > size || size - offset < 0x840) return true;
        Word n = std::min<Word>(sizeof(buf), size - offset);
        if (!file.Read(offset, buf, n)) return true;
        const Word version = Read16(buf);
        if (version != 1 && version != 2 && version != 3 && version != 0x103) return true;
        for (int y = 0; y < 32; ++y)
            for (int x = 0; x < 32; ++x) {
                int tile = 4 * (y / 8) + x / 8;
                Word index = (buf[32 + 32 * tile + 4 * (y & 7) + (x & 7) / 2] >> (4 * (x & 1))) & 15;
                if (!index) continue;
                auto channel = [](unsigned v) { return (v & 31) * 255 / 31; };
                Word p = Read16(buf + 0x220 + 2 * index);
                icon[y * 32 + x] =
                    0xff000000 | channel(p) | (channel(p >> 5) << 8) | (channel(p >> 10) << 16);
                hasIcon = true;
            }
        for (int lang : {1, 6, 0, 2, 3, 4, 5, 7}) {
            if ((lang == 6 && version < 2) || (lang == 7 && version < 3)) continue;
            Word start = 0x240 + lang * 256;
            if (start + 256 > n) continue;
            int count = 0;
            for (int i = 0; i < 128; ++i) {
                Word u = Read16(buf + start + 2 * i);
                if (!u || u == 0xffff) break;
                if (u == 13) continue;
                if (u < 32 && u != 10) u = ' ';
                if (count || u > 32) title[count++] = char16_t(u);
            }
            if (count) break;
        }
        return true;
    }
};
} // namespace belle
