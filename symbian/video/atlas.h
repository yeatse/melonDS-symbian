// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "types.h"
#include "../app/profile.h"
#include <GLES2/gl2.h>
#include <algorithm>
#include <cstring>
#include <vector>

namespace belle::raster {
using namespace melonDS;

// DS textures side by side in a few GL textures, as a change of the texture
// between two draws costs the phone more than the draws. The shader wraps the
// coordinates. Works as the loader of melonDS' Texcache, whose handles are
// indices of slots.
struct Atlas {
    static constexpr u32 Budget = 12 * 1024 * 1024, Side = 512, HotSide = 256;
    // Texels at the corner of a page that make a white 8x8 texture
    static constexpr u32 White = 0x1f3f3f3f;
    struct Page {
        GLuint name;
        u16 w, h;
        bool hot;
        bool white;
        u64 rows[Side / 8]; // a bit for each used tile of 8x8 texels
    };
    struct Slot {
        u16 page, x, y, w, h;
        u8 heat;
        u32 frame; // of the last upload
    };
    std::vector<Page> pages;
    std::vector<Slot> slots;
    u32 bytes = 0, frame = 0;
    bool full = false;

    ~Atlas() { Clear(); }
    void Clear() {
        for (const Page &p : pages)
            glDeleteTextures(1, &p.name);
        pages.clear();
        slots.assign(1, {});
        bytes = 0;
        full = false;
    }
    bool AddPage(u32 w, u32 h, bool hot) {
        if (bytes + 4 * w * h > Budget)
            return false;
        Page p{};
        p.w = w;
        p.h = h;
        p.hot = hot;
        glGenTextures(1, &p.name);
        glBindTexture(GL_TEXTURE_2D, p.name);
        for (GLenum filter : {GL_TEXTURE_MIN_FILTER, GL_TEXTURE_MAG_FILTER})
            glTexParameteri(GL_TEXTURE_2D, filter, GL_NEAREST);
        for (GLenum wrap : {GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T})
            glTexParameteri(GL_TEXTURE_2D, wrap, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        bytes += 4 * w * h;
        pages.push_back(p);
        return true;
    }
    // The corner of every shared page is white, for polygons without texture.
    void Whiten(Page &p) {
        u32 texels[64];
        std::fill_n(texels, 64, White);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 8, 8, GL_RGBA, GL_UNSIGNED_BYTE, texels);
        p.rows[0] |= 1;
        p.white = true;
    }
    bool Find(Slot &s, bool hot) {
        const u32 w = s.w / 8, h = s.h / 8;
        const u64 mask = w == 64 ? ~u64(0) : (u64(1) << w) - 1;
        for (u32 n = 0; n < pages.size(); ++n) {
            Page &p = pages[n];
            if (p.hot != hot || p.w > Side || p.h > Side)
                continue;
            for (u32 y = 0; y + h <= p.h / 8u; y += h) {
                u64 used = 0;
                for (u32 i = 0; i < h; ++i)
                    used |= p.rows[y + i];
                for (u32 x = 0; x + w <= p.w / 8u; x += w)
                    if (!(used >> x & mask)) {
                        for (u32 i = 0; i < h; ++i)
                            p.rows[y + i] |= mask << x;
                        s.page = n;
                        s.x = x * 8;
                        s.y = y * 8;
                        return true;
                    }
            }
        }
        return false;
    }
    bool Place(Slot &s, bool hot) {
        const u32 side = hot ? HotSide : Side;
        if (s.w > side || s.h > side || (s.w == side && s.h == side)) {
            if (hot || !AddPage(s.w, s.h, false))
                return false;
            s.page = pages.size() - 1;
            s.x = s.y = 0;
            std::fill_n(pages.back().rows, Side / 8, ~u64(0));
            return true;
        }
        if (Find(s, hot))
            return true;
        if (!AddPage(side, side, hot))
            return false;
        // A texture of half a page only fits next to the white corner
        Whiten(pages.back());
        return Find(s, hot);
    }

    // The interface to Texcache
    struct Loader {
        Atlas *atlas;
        u32 Layers(u32, u32) const { return 1; }
        u32 GenerateTexture(u32 w, u32 h, u32) { return atlas->Allocate(w, h); }
        void UploadTexture(u32 slot, u32 w, u32 h, u32, const u32 *data) { atlas->Upload(slot, w, h, data); }
        void DeleteTexture(u32) {}
    };
    u32 Allocate(u32 w, u32 h) {
        Slot s{};
        s.w = w;
        s.h = h;
        if (!Place(s, false)) {
            full = true;
            return 0;
        }
        slots.push_back(s);
        return slots.size() - 1;
    }
    void Upload(u32 slot, u32 w, u32 h, const u32 *data) {
        if (!slot)
            return;
        Slot &s = slots[slot];
        // A page that the GPU still draws from may have to be copied before
        // it can change. Animated textures move to small pages of their own.
        s.heat = s.frame && frame - s.frame < 64 ? std::min(s.heat + 1, 100) : 0;
        s.frame = frame;
        if (s.heat == 3 && !pages[s.page].hot) {
            Slot to = s;
            if (Place(to, true)) {
                Page &p = pages[s.page];
                const u64 mask = w == Side ? ~u64(0) : (u64(1) << w / 8) - 1;
                if (p.w <= Side && p.h <= Side)
                    for (u32 i = 0; i < h / 8; ++i)
                        p.rows[s.y / 8 + i] &= ~(mask << s.x / 8);
                s = to;
            }
        }
        glBindTexture(GL_TEXTURE_2D, pages[s.page].name);
        glTexSubImage2D(GL_TEXTURE_2D, 0, s.x, s.y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, data);
        profile::sample.texBytes += 4 * w * h;
        ++profile::sample.uploads;
    }
};
} // namespace belle::raster
