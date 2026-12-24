// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "../app/profile.h"
#include "compare.h"
#include "types.h"
#include <GLES2/gl2.h>
#include <cstring>
#include <memory>

// The pictures of the objects of one 2D engine as color indices, one byte per
// pixel. A picture is decoded when an object first shows it and again when its
// bytes differ, so the GPU reads one texel per pixel and needs no address
// arithmetic. Games that write the same tiles again in every frame cost no more
// than a comparison.
namespace belle::objects {
using namespace melonDS;
class Pictures {
public:
    struct Picture {
        u32 key, version;
        u16 x, y; // in the texture
        u16 first, rows; // rows of memory
        s16 next;
        bool changed; // since the last call of Begin
    };

private:
    static constexpr unsigned Width = 512, Cell = 64, Lists = 256, Most = 2048;
    GLuint texture = 0, bytes = 0;
    unsigned size = 0; // rows of memory
    std::unique_ptr<u32[]> mirror;
    // Counts the changes of memory. Each row knows its last one.
    u32 clock = 0, versions[512]{}, copied = 0;
    unsigned height = 0, used = 0, count = 0;
    // The cell in use for each shape, and the pictures in it
    s16 cells[16], filled[16];
    s16 lists[Lists];
    std::unique_ptr<Picture[]> pictures;
    unsigned uses = 0; // calls of Begin since the texture was emptied

    void Texture(GLuint &name, int w, int h, GLenum format) {
        if (!name)
            glGenTextures(1, &name);
        glBindTexture(GL_TEXTURE_2D, name);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexImage2D(GL_TEXTURE_2D, 0, format, w, h, 0, format, GL_UNSIGNED_BYTE, nullptr);
    }
    void Decode(const Picture &p, unsigned w, unsigned h) {
        alignas(4) u8 image[64 * 64];
        const u8 *mem = reinterpret_cast<const u8 *>(mirror.get());
        const bool wide = p.key & Wide, flat = p.key & Flat;
        const unsigned unit = wide ? 64 : 32, mask = size * 512 - 1;
        const unsigned start = (p.key & 0x3fff) * 32, pitch = flat ? 1024 : w / 8 * unit;
        for (unsigned y = 0; y < h; y += 8)
            for (unsigned x = 0; x < w; x += 8) {
                const u32 *from = reinterpret_cast<const u32 *>(mem + ((start + y / 8 * pitch + x / 8 * unit) & mask));
                u32 *to = reinterpret_cast<u32 *>(image + y * w + x);
                for (unsigned line = 0; line < 8; ++line, to += w / 4) {
                    if (wide) {
                        to[0] = *from++;
                        to[1] = *from++;
                        continue;
                    }
                    const auto spread = [](u32 v) {
                        v = (v | v << 8) & 0x00ff00ff;
                        return (v | v << 4) & 0x0f0f0f0f;
                    };
                    const u32 v = *from++;
                    to[0] = spread(v & 0xffff);
                    to[1] = spread(v >> 16);
                }
            }
        glTexSubImage2D(GL_TEXTURE_2D, 0, p.x, p.y, w, h, GL_LUMINANCE, GL_UNSIGNED_BYTE, image);
        profile::sample.objBytes += w * h;
    }
    void Clear() {
        used = count = uses = 0;
        memset(lists, 255, sizeof(lists));
        memset(cells, 255, sizeof(cells));
    }

public:
    enum : u32 { Wide = 1 << 14, Flat = 1 << 15 }; // 256 colors, tiles in two dimensions
    ~Pictures() {
        glDeleteTextures(1, &texture);
        glDeleteTextures(1, &bytes);
    }
    bool Init(unsigned rows) {
        size = rows;
        height = 256;
        mirror.reset(new (std::nothrow) u32[rows * 128]());
        pictures.reset(new (std::nothrow) Picture[Most]);
        if (!mirror || !pictures)
            return false;
        Texture(texture, Width, height, GL_LUMINANCE);
        Clear();
        return true;
    }
    // Takes over a row of memory.
    void Update(unsigned row, const u8 *mem) {
        u32 *old = mirror.get() + 128 * row;
        const u32 *now = reinterpret_cast<const u32 *>(mem + 512 * row);
        if (EqualPixels(old, now, 128))
            return;
        memcpy(old, now, 512);
        versions[row] = clock + 1;
    }
    // Ends a set of changes. Returns whether there were any.
    bool Changed() {
        bool any = false;
        for (unsigned i = 0; i < size && !any; ++i)
            any = versions[i] > clock;
        clock += any;
        return any;
    }
    // Whether some of the rows changed after a value of Clock()
    bool Newer(unsigned first, unsigned rows, u32 than) const {
        for (unsigned i = 0; i < rows; ++i)
            if (versions[(first + i) & (size - 1)] > than)
                return true;
        return false;
    }
    u32 Clock() const { return clock; }
    unsigned Name() const { return texture; }
    float ScaleX() const { return 1.f / Width; }
    float ScaleY() const { return 1.f / height; }
    void Begin() {
        ++uses;
        for (unsigned i = 0; i < count; ++i)
            pictures[i].changed = false;
        glBindTexture(GL_TEXTURE_2D, texture);
    }
    // Makes room after Find() did not find any. The objects so far have to be
    // looked up again. The largest texture holds 128 objects of any size.
    void Empty() {
        // Not filled by many pictures over time but by those of a few frames
        if (uses < 60 && height < 1024) {
            height *= 2;
            Texture(texture, Width, height, GL_LUMINANCE);
        }
        Clear();
    }
    // block: 32-byte unit of the first tile
    const Picture *Find(unsigned block, u32 kind, unsigned shape, unsigned w, unsigned h) {
        const u32 key = (block & (size * 16 - 1)) | kind | shape << 16;
        const unsigned list = (key ^ key >> 8 ^ key >> 14) % Lists;
        Picture *p = nullptr;
        for (int i = lists[list]; i >= 0 && !p; i = pictures[i].next)
            if (pictures[i].key == key)
                p = &pictures[i];
        if (!p) {
            const int across = Cell / w, room = across * (Cell / h);
            if (cells[shape] < 0 || filled[shape] == room) {
                if (used == Width / Cell * (height / Cell))
                    return nullptr;
                cells[shape] = used++;
                filled[shape] = 0;
            }
            if (count == Most)
                return nullptr;
            const int n = filled[shape]++, cell = cells[shape];
            p = &pictures[count];
            p->key = key;
            p->x = cell % (Width / Cell) * Cell + n % across * w;
            p->y = cell / (Width / Cell) * Cell + n / across * h;
            p->first = (block & (size * 16 - 1)) / 16;
            const unsigned length = kind & Flat ? 1024 * (h / 8) : w * h >> !(kind & Wide);
            p->rows = (block % 16 * 32 + length + 511) / 512;
            p->next = lists[list];
            lists[list] = count++;
        } else if (!Newer(p->first, p->rows, p->version))
            return p;
        p->version = clock;
        p->changed = true;
        Decode(*p, w, h);
        return p;
    }
    // The bytes as a texture of 512 per row, for bitmap objects
    GLuint Bytes() {
        if (!bytes) {
            Texture(bytes, 128, size, GL_RGBA);
            copied = 0;
            for (unsigned i = 0; i < size; ++i)
                versions[i] = std::max<u32>(versions[i], 1);
            clock = std::max<u32>(clock, 1);
        } else
            glBindTexture(GL_TEXTURE_2D, bytes);
        for (unsigned from = 0; copied != clock && from < size;) {
            unsigned to = from;
            while (to < size && versions[to] > copied)
                ++to;
            if (to > from) {
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, from, 128, to - from, GL_RGBA, GL_UNSIGNED_BYTE,
                                mirror.get() + 128 * from);
                profile::sample.objBytes += 512 * (to - from);
            }
            from = to + 1;
        }
        copied = clock;
        return bytes;
    }
};
} // namespace belle::objects
