// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "GPU3D.h"
#include "../app/profile.h"
#include <GLES2/gl2.h>
#include <algorithm>
#include <cstring>
#include <vector>

// Display lists that come again unchanged in every frame stay in a vertex
// buffer. The GPU transforms and lights them, with up to 16 places and lights
// at once in the uniforms, so that a frame still takes only a few draws.
namespace belle::raster {
using namespace melonDS;

// spot: position and first uniform, shape: normal and the first uniform of the
// place whose light adds to the color, or -1. Each place takes seven uniforms: the
// rows of the matrix, the direction of the first light in the space of the
// normals, the products of the lights with the material, and what is there
// without them. The direction of the second light is in the fourth components.
// Both products are whole numbers below 1024 and share a component, as there is
// no room for more uniforms. Like the DS, put the vertices on whole pixels, or
// gaps show between the parts of a figure.
constexpr char meshVS[] = R"(
attribute vec4 spot, color, place, info, shape;
attribute vec2 st, wrap;
uniform vec4 m[112];
varying highp vec2 uv;
varying mediump vec4 v, kind;
varying highp vec4 tile, period;
void main(){
    int i=int(spot.w), j=int(max(shape.w,0.));
    vec4 p=vec4(spot.xyz,1.);
    p=vec4(dot(p,m[i]),dot(p,m[i+1]),dot(p,m[i+2]),dot(p,m[i+3]));
    vec2 at=vec2(0.);
    if(p.w>0.) {
        at=p.xy/p.w*vec2(128.,96.);
        at=floor(at+.002)-at;
    }
    p.xy+=(at+.4)*vec2(1./128.,1./96.)*p.w;
    gl_Position=p;
    vec4 a=m[j+4], b=m[j+5], c=m[j+6];
    vec3 second=floor(b.rgb*.0009765625+.0001);
    vec3 l=c.rgb+(b.rgb-second*1024.)*max(dot(shape.xyz,a.xyz),0.)+second*max(dot(shape.xyz,vec3(a.w,b.w,c.w)),0.);
    l=floor(min(l,31.)+.01);
    v=vec4(color.rgb+step(0.,shape.w)*(l*2.+sign(l)),color.a);
    uv=st*.0625;
    kind=info;
    tile=place*8.;
    vec2 size=tile.zw*max(wrap,vec2(1.));
    period=vec4(size,min(wrap,vec2(1.))/size);
})";

struct Meshes {
    static constexpr u32 Capacity = 49152, Places = 16, Rows = 7, MaxIndices = 3 * 65536;
    struct Point {
        s16 x, y, z, first;
        s8 normal[3];
        s8 light;
        s16 s, t;
        u32 color, place, info, wrap;
    };
    static_assert(sizeof(Point) == 32);
    struct Palette {
        const GeoState *states[Places];
        u32 used; // places up to the last one
        float rows[Places * Rows][4];
    };
    struct Draw {
        u32 page, mode, palette, first, count;
    };
    struct Item {
        const GeoMesh *mesh;
        u32 draw, base;
        u32 sides; // the culling bits of the polygon attributes
    };
    // The driver waits or copies the whole buffer when it changes while the GPU
    // reads it. So there are copies, and new points go to the one that has been
    // idle for the longest time, together with all others that it lacks.
    struct Copy {
        GLuint name = 0;
        u32 filled = 0, drawn = 0;
    } copies[3];
    std::vector<Point> all;
    std::vector<Palette> palettes;
    std::vector<Draw> draws;
    std::vector<Item> items, last;
    std::vector<u16> indices;
    GLuint orders[3]{};
    unsigned turn = 0, front = 0;
    u32 top = 0, epoch = 0, frame = 0;
    static inline u32 epochs = 0;

    ~Meshes() {
        for (const Copy &c : copies)
            glDeleteBuffers(1, &c.name);
        glDeleteBuffers(3, orders);
    }
    void Init() {
        glGenBuffers(3, orders);
        for (Copy &c : copies) {
            glGenBuffers(1, &c.name);
            glBindBuffer(GL_ARRAY_BUFFER, c.name);
            glBufferData(GL_ARRAY_BUFFER, Capacity * sizeof(Point), nullptr, GL_STATIC_DRAW);
        }
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        Restart();
    }
    void Restart() {
        epoch = ++epochs;
        top = 0;
        all.clear();
        for (Copy &c : copies)
            c.filled = 0;
        last.clear();
        indices.clear();
    }
    static void Fill(float (*to)[4], const GeoState &s, float near) {
        float r[4][4];
        for (int i = 0; i < 4; ++i)
            for (int k = 0; k < 4; ++k)
                r[i][k] = s.Rows[i][k] * (k < 3 ? 1 / 65536.f : 1.f);
        const float w = s.Width / 256.f, h = s.Height / -192.f, x = (s.X + s.Width * .5f) / 128 - 1,
                    y = (s.Y + s.Height * .5f) / 96 - 1;
        for (int k = 0; k < 4; ++k) {
            to[0][k] = r[0][k] * w + r[3][k] * x;
            to[1][k] = r[1][k] * h + r[3][k] * y;
            // The DS rounds Z down by this much. A sky at the far plane is
            // still in front of the clear depth.
            to[2][k] = near > 0 ? r[3][k] : r[2][k] - r[3][k] * (1 / 16384.f);
            to[3][k] = r[3][k];
        }
        if (near > 0)
            to[2][3] -= 2 * near;
        for (int k = 0; k < 3; ++k) {
            to[4][k] = s.Vector[0][k] * (4 / 512.f / 16384);
            to[4 + k][3] = s.Vector[1][k] * (4 / 512.f / 16384);
            to[5][k] = s.Diffuse[0][k] + s.Diffuse[1][k] * 1024;
            to[6][k] = s.Base[k] * (1 / 16384.f);
        }
    }
    void Bake(const GeoMesh &mesh, const GeoMesh::Copy &c, bool transformed) {
        const u32 info = (c.Attr >> 24 & 63) | (c.Attr >> 15 & 1) << 8 | (c.Attr & 0xff) << 16 |
                         u32((c.Attr & 0x3000) == 0x1000) << 24;
        for (const auto &p : mesh.Points) {
            Point &to = all.emplace_back();
            to.x = p.X;
            to.y = p.Y;
            to.z = p.Z;
            to.first = c.Slots[p.Place] * Rows;
            memcpy(to.normal, p.Normal, 3);
            to.light = p.Kind == GeoMesh::Fixed ? -1 : c.Slots[p.Kind == GeoMesh::Lit ? p.Light : p.Place] * Rows;
            to.s = transformed ? (p.S * c.Tex[0] + p.T * c.Tex[1] + c.Tex[2]) >> 12 : p.S;
            to.t = transformed ? (p.S * c.Tex[3] + p.T * c.Tex[4] + c.Tex[5]) >> 12 : p.T;
            const auto channel = [&](u32 shift) {
                const u32 v = p.Color >> shift & 31;
                return v ? v * 2 + 1 : 0;
            };
            to.color = 31u << 24;
            if (to.light < 0)
                to.color |= channel(0) | channel(5) << 8 | channel(10) << 16;
            to.place = c.Place;
            to.info = info;
            to.wrap = c.Wrap;
        }
    }
    // Finds places in the last palette for the states of a mesh. Returns the
    // copy of the mesh, or null if the palette is full.
    const GeoMesh::Copy *Take(const GeoFrame &f, const GeoInstance &in, GeoMesh::Copy key, float near) {
        auto &copies = in.Mesh->Copies;
        Palette &p = palettes.back();
        const u32 places = in.Mesh->Places;
        const u16 *const states = &f.Places[in.First];
        GeoMesh::Copy *found = nullptr;
        u32 same = 0, best = ~0u;
        for (auto &c : copies) {
            if (c.Epoch != epoch || memcmp(&c, &key, offsetof(GeoMesh::Copy, Base)))
                continue;
            ++same;
            // The fewer new places, the better
            u32 added = 0;
            for (u32 i = 0; i < places && added < best; ++i)
                if (const GeoState *there = p.states[c.Slots[i]]; !there)
                    ++added;
                else if (there != &f.States[states[i]])
                    added = ~0u;
            if (added < best) {
                best = added;
                found = &c;
            }
        }
        if (!found) {
            // Further copies do not help much against a full palette.
            if (same >= Places)
                return nullptr;
            // Places of one mesh stay apart, as their states may differ later.
            bool own[Places]{};
            for (u32 i = 0; i < places; ++i) {
                u32 slot = 0;
                while (slot < Places && (own[slot] || p.states[slot] != &f.States[states[i]]))
                    ++slot;
                if (slot == Places)
                    for (slot = 0; slot < Places && (own[slot] || p.states[slot]);)
                        ++slot;
                if (slot == Places)
                    return nullptr;
                own[slot] = true;
                key.Slots[i] = slot;
            }
            if (copies.size() > 32)
                std::erase_if(copies, [&](const auto &c) { return c.Epoch != epoch || frame - c.Frame > 60; });
            key.Base = top;
            key.Epoch = epoch;
            top += in.Mesh->Points.size();
            if (top > Capacity)
                return nullptr;
            found = &copies.emplace_back(key);
            Bake(*in.Mesh, key, in.TexParam >> 30 == 1 && key.TexParam);
        }
        found->Frame = frame;
        for (u32 i = 0; i < places; ++i) {
            const u32 slot = found->Slots[i];
            if (p.states[slot])
                continue;
            const GeoState &state = f.States[states[i]];
            p.states[slot] = &state;
            p.used = std::max(p.used, slot + 1);
            Fill(&p.rows[slot * Rows], state, near);
        }
        return found;
    }
    // find(param, palette) returns the tile of a texture.
    bool Collect(const GeoFrame &f, u32 alphaRef, float near, auto &&find) {
        ++frame;
        draws.clear();
        items.clear();
        palettes.clear();
        if (f.Instances.empty())
            return true;
        palettes.emplace_back();
        for (const GeoInstance &in : f.Instances) {
            GeoMesh::Copy key{};
            const auto &tile = find(in.TexParam, in.TexPalette);
            key.TexParam = tile.param;
            key.TexPalette = tile.palette;
            key.Attr = (in.Attr & 0x3f008000) | (in.Attr & 0x30) << 8 | alphaRef;
            key.Place = tile.place;
            key.Wrap = tile.wrap;
            if (tile.param)
                memcpy(key.Tex, in.Tex, sizeof(key.Tex));
            const u32 page = tile.page, mode = (in.Attr & 0x4000) | ((in.Attr & 0x30) == 0x20 ? 2 : 0);
            const auto *copy = Take(f, in, key, near);
            if (!copy && top <= Capacity) {
                palettes.emplace_back();
                copy = Take(f, in, key, near);
            }
            if (!copy)
                return false;
            const u32 palette = palettes.size() - 1;
            u32 d = draws.size();
            while (d && (draws[d - 1].palette != palette || draws[d - 1].page != page || draws[d - 1].mode != mode))
                --d;
            if (!d) {
                draws.push_back({page, mode, palette, 0, 0});
                d = draws.size();
            }
            items.push_back({in.Mesh, d - 1, copy->Base, in.Attr >> 6 & 3});
        }
        return true;
    }
    // Everything that needs the GPU before the first draw
    void Upload() {
        if (draws.empty())
            return;
        if (copies[front].filled < all.size()) {
            for (u32 i = 0; i < 3; ++i)
                if (copies[i].drawn < copies[front].drawn)
                    front = i;
            Copy &c = copies[front];
            glBindBuffer(GL_ARRAY_BUFFER, c.name);
            glBufferSubData(GL_ARRAY_BUFFER, c.filled * sizeof(Point), (all.size() - c.filled) * sizeof(Point),
                            &all[c.filled]);
            c.filled = all.size();
        }
        copies[front].drawn = frame;
        // Mostly the same meshes as before
        const bool same = items.size() == last.size() && !memcmp(items.data(), last.data(), items.size() * sizeof(Item));
        if (!same || indices.empty())
            turn = (turn + 1) % 3;
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, orders[turn]);
        if (same && !indices.empty()) {
            for (Draw &d : draws)
                d.first = d.count = 0;
            for (const Item &i : items)
                draws[i.draw].count += i.mesh->Indices.size() * (i.sides == 3 ? 2 : 1);
            for (u32 d = 1; d < draws.size(); ++d)
                draws[d].first = draws[d - 1].first + draws[d - 1].count;
            return;
        }
        indices.clear();
        for (u32 d = 0; d < draws.size(); ++d) {
            draws[d].first = indices.size();
            for (const Item &item : items) {
                if (item.draw != d)
                    continue;
                // The GPU always leaves out the back, so both sides take
                // two triangles.
                const auto &from = item.mesh->Indices;
                const u32 n = from.size(), base = item.base;
                std::size_t at = indices.size();
                indices.resize(at + (item.sides == 3 ? 2 * n : n));
                u16 *to = &indices[at];
                if (item.sides & 2)
                    for (u32 i = 0; i < n; ++i)
                        *to++ = from[i] + base;
                if (item.sides & 1)
                    for (u32 i = 0; i < n; i += 3) {
                        *to++ = from[i] + base;
                        *to++ = from[i + 2] + base;
                        *to++ = from[i + 1] + base;
                    }
            }
            draws[d].count = indices.size() - draws[d].first;
        }
        last = items;
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, indices.size() * sizeof(u16), indices.data(), GL_STREAM_DRAW);
    }
    void Pointers() {
        for (int i = 0; i < 7; ++i)
            glEnableVertexAttribArray(i);
        glBindBuffer(GL_ARRAY_BUFFER, copies[front].name);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, orders[turn]);
        const auto at = [](std::size_t offset) { return reinterpret_cast<const void *>(offset); };
        glVertexAttribPointer(0, 4, GL_SHORT, GL_FALSE, sizeof(Point), at(offsetof(Point, x)));
        glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_FALSE, sizeof(Point), at(offsetof(Point, color)));
        glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_FALSE, sizeof(Point), at(offsetof(Point, place)));
        glVertexAttribPointer(3, 4, GL_UNSIGNED_BYTE, GL_FALSE, sizeof(Point), at(offsetof(Point, info)));
        glVertexAttribPointer(4, 4, GL_BYTE, GL_FALSE, sizeof(Point), at(offsetof(Point, normal)));
        glVertexAttribPointer(5, 2, GL_SHORT, GL_FALSE, sizeof(Point), at(offsetof(Point, s)));
        glVertexAttribPointer(6, 2, GL_UNSIGNED_BYTE, GL_FALSE, sizeof(Point), at(offsetof(Point, wrap)));
    }
};
} // namespace belle::raster
