// SPDX-License-Identifier: GPL-3.0-or-later
#include "compose.h"
#include "compare.h"
#include "../app/display.h"
#include "../app/profile.h"
#include "gpu_stats.h"
#include "raster.h"
#include "guard.h"
#include "layers.h"
#include "objects.h"
#include "GPU.h"
#include <GLES2/gl2.h>
#include <e32debug.h>
#include <algorithm>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace belle::compose {
using namespace melonDS;
namespace {
// All framebuffer textures use DS row zero at the bottom. Work in units of
// a 512-byte VRAM dirty row so no interpolated 19-bit address is required.
constexpr char vs[] = R"(
attribute vec2 pos;
void main(){gl_Position=vec4(pos,0.,1.);}
)";
void InitTexture(GLuint id, int w, int h, GLenum format = GL_RGBA) {
    glBindTexture(GL_TEXTURE_2D, id);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, h == 192 ? GL_CLAMP_TO_EDGE : GL_REPEAT);
    if (h == 192)
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, format, w, h, 0, format, GL_UNSIGNED_BYTE, nullptr);
}

// Objects made of tiles, from their decoded pictures. This shader has to stay
// small: objects overlap and cover several screens in some menus.
constexpr char objectVS[] = R"(
attribute vec4 dest, box, attribs;
varying highp vec2 at;
varying highp vec4 limits;
varying mediump vec4 flags;
void main(){
    gl_Position=vec4(dest.xy*vec2(1./128.,1./96.)-1.,0.,1.);
    at=dest.zw;limits=box;flags=attribs;
}
)";
constexpr char objectFS[] = R"(
precision highp float;
varying highp vec2 at;
varying highp vec4 limits;
varying mediump vec4 flags;
uniform sampler2D pictures;
void main(){
    float index=floor(texture2D(pictures,clamp(at,limits.xy,limits.zw)).r*255.+.5);
    if(index<.5)discard;
    gl_FragColor=vec4(index+flags.x,flags.w,flags.y,flags.z)/255.+.0005;
}
)";
// Bitmap objects, from the bytes of memory
constexpr char bitmapVS[] = R"(
attribute vec4 dest, sizeInfo, matrixInfo, imageInfo;
varying highp vec4 bounds,rot,info;
varying highp vec2 local;
void main(){
    gl_Position=vec4(dest.xy*vec2(1./128.,1./96.)-1.,0.,1.);
    local=dest.zw;
    bounds=sizeInfo;rot=matrixInfo;info=imageInfo;
}
)";
constexpr char bitmapFS[] = R"(
precision highp float;
varying highp vec4 bounds,rot,info;
varying highp vec2 local;
uniform sampler2D bytes;
uniform float pitch;
float rem(float x,float n,float r){return x-n*floor(x*r);}
void main(){
    vec2 p=floor(local)-bounds.zw;
    vec2 t=floor(bounds.xy*0.5+vec2(dot(p,rot.xy),dot(p,rot.zw)));
    if(min(t.x,t.y)<0. || t.x>=bounds.x || t.y>=bounds.y)discard;
    // First byte, bytes per line, priority, alpha. Interpolation is not exact.
    vec2 from=floor(info.xy+.5)*.001953125;
    float line=from.x+t.y*from.y;
    float offset=fract(line)*512.+t.x*2.;
    float row=floor(line)+floor(offset*.001953125);
    offset=rem(offset,512.,.001953125);
    vec4 tex=floor(texture2D(bytes,vec2((floor(offset*.25)+0.5)*.0078125,(row+0.5)*pitch))*255.+0.5);
    vec2 c=rem(offset,4.,.25)<2.?tex.rg:tex.ba;
    if(c.y<128.)discard;
    gl_FragColor=vec4(c,info.zw)/255.+.0005;
}
)";

// A part of the screen: for each eight lines a bit for eight pixels, the left
// ones first. A full-screen pass costs the GPU of the phone about a millisecond.
// It limits the objects that are drawn. A picture is always composed whole.
struct Area {
    static constexpr int Rows = 24;
    u32 rows[Rows]{};
    void Clear() { memset(rows, 0, sizeof(rows)); }
    void Fill() { memset(rows, 255, sizeof(rows)); }
    bool Empty() const {
        return std::all_of(rows, rows + Rows, [](u32 row) { return !row; });
    }
    // Calls f(row, bits) for a rectangle.
    template <typename F> static void Each(int x, int y, int w, int h, F &&f) {
        const int l = std::max(x, 0) >> 3, r = (std::min(x + w, 256) + 7) >> 3;
        if (l >= r)
            return;
        const u32 bits = (r == 32 ? ~0u : (1u << r) - 1) & ~0u << l;
        for (int i = std::max(y, 0) >> 3, end = (std::min(y + h, 192) + 7) >> 3; i < end; ++i)
            f(i, bits);
    }
    void Add(int x, int y, int w, int h) {
        Each(x, y, w, h, [&](int i, u32 bits) { rows[i] |= bits; });
    }
    bool Contains(int x, int y, int w, int h) const {
        bool all = true;
        Each(x, y, w, h, [&](int i, u32 bits) { all &= !(bits & ~rows[i]); });
        return all;
    }
    void Add(const Area &a) {
        for (int i = 0; i < Rows; ++i)
            rows[i] |= a.rows[i];
    }
};
// The same as rectangles that do not overlap, within a range of lines
struct Shape {
    struct Rect {
        int x, y, w, h;
    } rects[Area::Rows * 16];
    unsigned count = 0;
    float points[Area::Rows * 16 * 12];
    Shape(const Area &a, int from, int to) {
        for (int i = from / 8; i * 8 < to; ++i) {
            const int top = std::max(i * 8, from), h = std::min(i * 8 + 8, to) - top;
            for (u32 bits = a.rows[i]; bits;) {
                const int l = __builtin_ctz(bits), gap = ~(bits >> l) ? __builtin_ctz(~(bits >> l)) : 32;
                const int r = std::min(32, l + gap);
                bits = r == 32 ? 0 : bits & ~0u << r;
                Add({l * 8, top, (r - l) * 8, h});
            }
        }
        float *p = points;
        for (unsigned i = 0; i < count; ++i)
            for (unsigned corner : {0, 1, 2, 2, 1, 3}) {
                *p++ = (rects[i].x + (corner & 1) * rects[i].w) / 128.f - 1;
                *p++ = (rects[i].y + (corner >> 1) * rects[i].h) / 96.f - 1;
            }
    }
    void Add(const Rect &n) {
        // Longer rather than one more
        for (unsigned i = count; i && rects[i - 1].y + rects[i - 1].h >= n.y; --i) {
            Rect &b = rects[i - 1];
            if (b.y + b.h == n.y && b.x == n.x && b.w == n.w) {
                b.h += n.h;
                return;
            }
        }
        rects[count++] = n;
    }
    void Bind() const { glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, points); }
    void Draw() const {
        for (unsigned i = 0; i < count; ++i)
            profile::sample.area += rects[i].w * rects[i].h;
        glDrawArrays(GL_TRIANGLES, 0, 6 * count);
    }
};

struct SpriteBatch {
    struct Vertex {
        float x, y, u, v, box[4], pal, priority, attr, ext;
    };
    struct BitmapVertex {
        float x, y, u, v, w, h, cx, cy, a, b, c, d, first, stride, priority, attr;
    };
    // Objects of one kind in a row
    struct Run {
        bool bitmap;
        unsigned first, count;
    };
    GLuint programs[2]{};
    GLint pitch = 0;
    std::vector<Vertex> points;
    std::vector<BitmapVertex> bitmaps;
    // Objects that are drawn, then those that form the OBJ window
    std::vector<Run> runs;
    unsigned visible = 0;
    Area changed; // where the picture of an object is new
    // Priorities that have solid and translucent objects
    u8 solid = 0, semi = 0;
    // What they cover, for solid and translucent objects of each priority
    Area covers[2][4];
    // Bitmap objects that show a capture where it was taken
    struct Pictures {
        Area area;
        int bank = -1, priority = 0, last = 0; // of the highest index
        bool Behind(const u16 *p, int n) const {
            const int prio = p[2] >> 10 & 3;
            return bank >= 0 && (prio > priority || (prio == priority && n > last));
        }
        // Games leave unused objects behind the picture, at the corner.
        bool Hides(const u16 *p, int n) const {
            if (!Behind(p, n) || (p[0] & 0xc00) == 0x800)
                return false;
            const int shape = (p[0] >> 14) | ((p[1] >> 12) & 12), twice = (p[0] >> 8 & 3) == 3;
            const int w = width[shape] << twice, h = height[shape] << twice;
            const int x = s32(u32(p[1]) << 23) >> 23, y = p[0] & 255;
            return area.Contains(x, y, w, h) && area.Contains(x, y - 256, w, h);
        }
    } pictures;
    static constexpr int width[] = {8, 16, 8, 8, 16, 32, 8, 8, 32, 32, 16, 8, 64, 64, 32, 8};
    static constexpr int height[] = {8, 8, 16, 8, 16, 8, 32, 8, 32, 16, 32, 8, 64, 32, 64, 8};
    // Adds an object of the OAM to an area.
    static void Cover(Area &a, const u16 *p) {
        const int type = (p[0] >> 8) & 3, shape = (p[0] >> 14) | ((p[1] >> 12) & 12);
        if (type == 2)
            return;
        const int w = width[shape] << (type == 3), h = height[shape] << (type == 3);
        const int x = s32(u32(p[1]) << 23) >> 23, y = p[0] & 255;
        a.Add(x, y, w, h);
        a.Add(x, y - 256, w, h);
    }
    // Adds what looks different after a change of the OAM.
    static void Compare(Area &a, const u16 *before, const u16 *after) {
        bool turned = false;
        for (unsigned i = 3; i < 512; i += 4)
            turned |= before[i] != after[i];
        for (unsigned i = 0; i < 512; i += 4)
            if (memcmp(before + i, after + i, 6) || (turned && ((before[i] | after[i]) & 256))) {
                Cover(a, before + i);
                Cover(a, after + i);
            }
    }
    // The held banks that objects show in another way, as those need the bytes
    u32 Others(const u16 *oam, u32 disp, const u32 *map, unsigned pages, u32 held) {
        u32 found = 0;
        pictures = Find(oam, disp, map, pages, held);
        for (int n = 0; n < 128; ++n) {
            const u16 *p = oam + 4 * n;
            if ((p[0] >> 8 & 3) == 2 || Shows(p, disp, map, pages, held) || pictures.Hides(p, n))
                continue;
            const int shape = (p[0] >> 14) | ((p[1] >> 12) & 12);
            // Something that looks out from behind the picture
            if ((p[2] >> 10 & 3) == pictures.priority && pictures.Behind(p, n))
                found |= 1u << pictures.bank;
            const bool direct = (p[0] >> 10 & 3) == 3;
            const int w = width[shape], h = height[shape];
            unsigned first, bytes;
            if (direct) {
                unsigned stride;
                first = Bitmap(p, disp, w, stride);
                bytes = stride * h;
            } else {
                const unsigned unit = (p[0] & 8192) ? 2 : 1;
                first = (p[2] & 1023) << ((disp & 16) ? 5 + (disp >> 20 & 3) : 5);
                bytes = (disp & 16) ? w * h / 2 * unit : 1024 * h / 8;
            }
            for (unsigned page = first >> 14; page <= (first + bytes - 1) >> 14; ++page)
                found |= map[page % pages] & held;
        }
        return found;
    }
    ~SpriteBatch() {
        for (GLuint program : programs)
            glDeleteProgram(program);
    }
    bool Init() {
        programs[0] = guard::Link("objects", objectVS, objectFS, {"dest", "box", "attribs"});
        programs[1] = guard::Link("bitmaps", bitmapVS, bitmapFS, {"dest", "sizeInfo", "matrixInfo", "imageInfo"});
        if (!programs[0] || !programs[1])
            return false;
        glUseProgram(programs[0]);
        glUniform1i(glGetUniformLocation(programs[0], "pictures"), 0);
        glUseProgram(programs[1]);
        glUniform1i(glGetUniformLocation(programs[1], "bytes"), 0);
        pitch = glGetUniformLocation(programs[1], "pitch");
        return pitch >= 0;
    }
    // Bytes of a bitmap object: the first one and those from line to line
    static unsigned Bitmap(const u16 *p, u32 disp, int w, unsigned &stride) {
        const unsigned tile = p[2] & 1023;
        stride = (disp & 0x40) ? w * 2 : (disp & 0x20) ? 512 : 256;
        return (disp & 0x40)   ? tile << (7 + ((disp >> 22) & 1))
               : (disp & 0x20) ? (tile & 31) << 4 | (tile & 0x3e0) << 7
                               : (tile & 15) << 4 | (tile & 0x3f0) << 7;
    }
    // The bank whose capture a solid bitmap object shows in its place, or -1.
    // Games cover a screen with such objects for 3D on both screens.
    static int Picture(const u16 *p, u32 disp, const u32 *map, unsigned pages, u32 held) {
        if (!held || (p[0] & 0x1f00) != 0xc00 || (p[1] & 0x3000) || p[2] >> 12 != 15 || (disp & 0x60) == 0x60)
            return -1;
        unsigned stride;
        const int w = width[(p[0] >> 14) | ((p[1] >> 12) & 12)];
        const unsigned first = Bitmap(p, disp, w, stride), page = first >> 14;
        const u32 banks = map[page % pages];
        if (stride != 512 || (p[1] & 511) != (first & 511) / 2 || (p[0] & 255u) != (first >> 9 & 255) ||
            (p[0] & 255) >= 192 || !(banks & held) || (banks & (banks - 1)))
            return -1;
        return __builtin_ctz(banks);
    }
    static Pictures Find(const u16 *oam, u32 disp, const u32 *map, unsigned pages, u32 held) {
        Pictures found;
        for (int n = 0; held && n < 128; ++n) {
            const u16 *p = oam + 4 * n;
            const int bank = Picture(p, disp, map, pages, held), prio = p[2] >> 10 & 3;
            if (bank < 0 || (found.bank >= 0 && (found.bank != bank || found.priority != prio)))
                continue;
            found.bank = bank;
            found.priority = prio;
            found.last = n;
            Cover(found.area, p);
        }
        return found;
    }
    bool Shows(const u16 *p, u32 disp, const u32 *map, unsigned pages, u32 held) const {
        return pictures.bank >= 0 && Picture(p, disp, map, pages, held) == pictures.bank &&
               (p[2] >> 10 & 3) == pictures.priority;
    }
    // Adds the triangles of an object at a corner of its box. Only the part of
    // the box that shows the picture reaches the GPU.
    void Add(const objects::Pictures &from, const objects::Pictures::Picture &p, const u16 *oam, const u16 *object,
             int x, int y, int w, int h, int bw, int bh, Vertex v) {
        struct Point {
            float x, y, u, v;
        } shape[2][8] = {{{0, 0}, {float(bw), 0}, {float(bw), float(bh)}, {0, float(bh)}}};
        const Point *found = shape[0];
        unsigned count = 4;
        if (object[0] & 256) {
            // The DS takes the texel at the corner of a pixel, GL at the center.
            // Texels are multiples of 1/256, so half of that avoids ties.
            const u16 *r = oam + ((object[1] >> 9) & 31) * 16 + 3;
            const float a = s16(r[0]) / 256.f, b = s16(r[4]) / 256.f, c = s16(r[8]) / 256.f, d = s16(r[12]) / 256.f;
            for (unsigned i = 0; i < 4; ++i) {
                Point &q = shape[0][i];
                const float px = q.x - .5f - bw / 2, py = q.y - .5f - bh / 2;
                q.u = w / 2 + a * px + b * py + 1 / 512.f;
                q.v = h / 2 + c * px + d * py + 1 / 512.f;
            }
            const float limits[] = {0, float(w), 0, float(h)};
            for (unsigned side = 0; side < 4; ++side) {
                const Point *in = shape[side & 1];
                Point *out = shape[~side & 1];
                unsigned n = 0;
                const auto inside = [&](const Point &q) {
                    const float value = (side & 2 ? q.v : q.u) - limits[side];
                    return side & 1 ? -value : value;
                };
                for (unsigned i = 0; i < count; ++i) {
                    const Point &q = in[i], &next = in[i + 1 < count ? i + 1 : 0];
                    const float at = inside(q), then = inside(next);
                    if (at >= 0)
                        out[n++] = q;
                    if ((at >= 0) != (then >= 0)) {
                        const float t = at / (at - then);
                        out[n++] = {q.x + (next.x - q.x) * t, q.y + (next.y - q.y) * t, q.u + (next.u - q.u) * t,
                                    q.v + (next.v - q.v) * t};
                    }
                }
                count = n;
            }
            if (count < 3)
                return;
        } else {
            const bool fx = object[1] & 0x1000, fy = object[1] & 0x2000;
            for (Point &q : shape[0]) {
                q.u = fx ? w - q.x : q.x;
                q.v = fy ? h - q.y : q.y;
            }
        }
        const float sx = from.ScaleX(), sy = from.ScaleY();
        v.box[0] = (p.x + .5f) * sx;
        v.box[1] = (p.y + .5f) * sy;
        v.box[2] = (p.x + w - .5f) * sx;
        v.box[3] = (p.y + h - .5f) * sy;
        const auto add = [&](const Point &q) {
            v.x = x + q.x;
            v.y = y + q.y;
            v.u = (p.x + q.u) * sx;
            v.v = (p.y + q.v) * sy;
            points.push_back(v);
        };
        for (unsigned i = 2; i < count; ++i) {
            add(found[0]);
            add(found[i - 1]);
            add(found[i]);
        }
    }
    enum Result { Good, Unsupported, NoRoom };
    // Collects the triangles of all objects. Pictures of tiles that changed
    // after the given value of the clock are new.
    bool Build(const u16 *oam, u32 disp, bool mosaic, const u32 *map, unsigned pages, u32 held,
               objects::Pictures &images, u32 clock) {
        for (;;) {
            images.Begin();
            const Result result = Collect(oam, disp, mosaic, map, pages, held, images, clock);
            if (result != NoRoom)
                return result == Good;
            images.Empty();
        }
    }
    Result Collect(const u16 *oam, u32 disp, bool mosaic, const u32 *map, unsigned pages, u32 held,
                   objects::Pictures &images, u32 clock) {
        points.clear();
        bitmaps.clear();
        runs.clear();
        changed.Clear();
        visible = 0;
        pictures = Find(oam, disp, map, pages, held);
        for (auto &kind : covers)
            for (Area &a : kind)
                a.Clear();
        solid = semi = 0;
        // Paint back to front. For equal priorities the lowest OAM index wins.
        for (int prio = 3; prio >= ((disp & 0x8000) ? -1 : 0); --prio) {
            const bool cutout = prio < 0;
            if (cutout)
                visible = runs.size();
            for (int n = 127; n >= 0; --n) {
                const u16 *p = oam + 4 * n;
                int type = (p[0] >> 8) & 3;
                const int kind = (p[0] >> 10) & 3;
                if (type == 2 || (kind == 2) != cutout || (!cutout && ((p[2] >> 10) & 3) != prio))
                    continue;
                const int shape = (p[0] >> 14) | ((p[1] >> 12) & 12);
                const int w = width[shape], h = height[shape], bw = w << (type == 3),
                          bh = h << (type == 3);
                const int x = s32(u32(p[1]) << 23) >> 23, y = p[0] & 255;
                if (x <= -bw || (y >= 192 && y + bh <= 256))
                    continue;
                if (Shows(p, disp, map, pages, held) || pictures.Hides(p, n))
                    continue;
                if ((p[0] & 0x1000) && mosaic && !cutout)
                    return Unsupported;
                const bool bitmap = kind == 3;
                if (bitmap && (!(p[2] >> 12) || (disp & 0x60) == 0x60))
                    continue;
                if (runs.size() == (cutout ? visible : 0) || runs.back().bitmap != bitmap)
                    runs.push_back({bitmap, unsigned(bitmap ? bitmaps.size() : points.size()), 0});
                const auto both = [&](auto &&add) {
                    if (y < 192)
                        add(y);
                    // A tall object may wrap around the 256-line coordinate space.
                    if (y + bh > 256)
                        add(y - 256);
                };
                const int attr = bitmap ? 193 + (p[2] >> 12) : kind == 1 ? 128 : 16;
                if (bitmap) {
                    unsigned stride;
                    const unsigned first = Bitmap(p, disp, w, stride);
                    if (images.Newer(first / 512, (first % 512 + stride * h + 511) / 512, clock))
                        Cover(changed, p);
                    BitmapVertex v{};
                    v.w = w;
                    v.h = h;
                    v.cx = bw / 2;
                    v.cy = bh / 2;
                    if (type & 1) {
                        const u16 *r = oam + ((p[1] >> 9) & 31) * 16 + 3;
                        v.a = s16(r[0]) / 256.f;
                        v.b = s16(r[4]) / 256.f;
                        v.c = s16(r[8]) / 256.f;
                        v.d = s16(r[12]) / 256.f;
                    } else {
                        const bool fx = p[1] & 0x1000, fy = p[1] & 0x2000;
                        v.a = fx ? -1 : 1;
                        v.d = fy ? -1 : 1;
                        v.cx -= fx;
                        v.cy -= fy;
                    }
                    v.first = first;
                    v.stride = stride;
                    v.priority = prio + 12;
                    v.attr = attr;
                    both([&](int top) {
                        for (unsigned corner : {0, 1, 2, 2, 1, 3}) {
                            v.u = (corner & 1) ? bw : 0;
                            v.v = (corner & 2) ? bh : 0;
                            v.x = x + v.u;
                            v.y = top + v.v;
                            bitmaps.push_back(v);
                        }
                    });
                    runs.back().count = bitmaps.size() - runs.back().first;
                } else {
                    const bool wide = p[0] & 8192, linear = disp & 16;
                    const unsigned block = (p[2] & 1023) << (linear ? ((disp >> 20) & 3) : 0);
                    const auto *picture = images.Find(block, (wide ? images.Wide : 0) | (linear ? 0 : images.Flat),
                                                      shape, w, h);
                    if (!picture)
                        return NoRoom;
                    if (picture->changed)
                        Cover(changed, p);
                    Vertex v{};
                    v.pal = wide ? 0 : ((p[2] >> 8) & 240);
                    v.priority = prio + 12;
                    v.attr = attr;
                    v.ext = wide && (disp >> 31) ? p[2] >> 12 : 16;
                    both([&](int top) { Add(images, *picture, oam, p, x, top, w, h, bw, bh, v); });
                    runs.back().count = points.size() - runs.back().first;
                }
                if (!cutout) {
                    (attr > 127 ? semi : solid) |= 1 << prio;
                    Cover(covers[attr > 127][prio], p);
                }
            }
        }
        if (!(disp & 0x8000))
            visible = runs.size();
        return Good;
    }
    void Draw(GLuint fb, objects::Pictures &images, unsigned rows, unsigned first, unsigned last) {
        gpu_stats::Bind(fb);
        glViewport(0, 0, 256, 192);
        glDisable(GL_DITHER);
        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);
        glActiveTexture(GL_TEXTURE0);
        for (unsigned i = first; i < last; ++i) {
            const Run &run = runs[i];
            if (!run.count)
                continue;
            glUseProgram(programs[run.bitmap]);
            const u8 *data = run.bitmap ? reinterpret_cast<const u8 *>(bitmaps.data())
                                        : reinterpret_cast<const u8 *>(points.data());
            const int stride = run.bitmap ? sizeof(BitmapVertex) : sizeof(Vertex);
            if (run.bitmap) {
                images.Bytes();
                glUniform1f(pitch, 1.f / rows);
            } else
                glBindTexture(GL_TEXTURE_2D, images.Name());
            const unsigned inputs = stride / 16;
            for (unsigned k = 0; k < inputs; ++k) {
                glEnableVertexAttribArray(k);
                glVertexAttribPointer(k, 4, GL_FLOAT, GL_FALSE, stride, data + 16 * k);
            }
            glDrawArrays(GL_TRIANGLES, run.first, run.count);
            for (unsigned k = 1; k < inputs; ++k)
                glDisableVertexAttribArray(k);
        }
        ++profile::sample.sprites;
    }
};

struct Registers {
    u32 disp, enable;
    u16 bg[4], x[4], y[4];
    u16 blend, brightness;
    u8 eva, evb, evy;
    u8 affine; // bits 2 and 3: BG2 and BG3 have a matrix
    u8 flat;   // those of them with the plain affine format
    u8 cutout; // layers in the OBJ window
    u8 mosaic, mosaicSize;
    s16 offset3D;
    bool full; // needs the shader with every feature
    bool film; // a bitmap whose pixels are all opaque
    // One more than the bank of the capture that a layer, and last the
    // objects, show without using the bytes of the bank
    u8 picture[5];
    struct Matrix {
        s32 ox, oy;
        s16 a, b, c, d;
    } matrix[2];
};
// Everything that decides the window mask of one line
struct WindowKey {
    u32 layers, range[2];
};
struct Strip {
    // Tiles, palette, objects, window masks, output, more window masks,
    // extended palettes, OBJ window
    GLuint textures[8]{}, fbo = 0, spriteFbo = 0, cutoutFbo = 0;
    bool gpuObj = false, validObj = false, supported = false;
    bool objTiles = false; // the pictures of objects follow the memory
    objects::Pictures images;
    u8 solid = 0, semi = 0; // priorities of the objects drawn on the GPU
    Area covers[2][4];
    SpriteBatch::Pictures pictures;
    // Where objects changed since the retained result
    Area touched;
    u32 disp = 0;
    alignas(8) u16 oam[512], palette[512];
    unsigned from = 0, to = 0, height = 0;
    bool fresh = false, used = false, complete = false;
    // Whether the last line shows tile memory, and whether the changes of
    // tile memory since the last line that did are still known
    bool tiled = false, known = false;
    bool steady = false; // the last line has no input from the CPU
    Registers reg{}, retained{};
    bool reusable = false;
    u32 sceneRevision = 0;
    u8 rendered[192]{};
    u32 obj[192][256];
    // Two sets, as games with 3D on both screens change the windows in every
    // other frame
    struct Masks {
        alignas(4) u8 rows[192][256];
        WindowKey keys[192]{};
        u32 first = 192, last = 0; // rows that the texture lacks
    } masks[2];
    unsigned mask = 0; // the set of this frame
    bool sizedMosaic = false;
    u32 staleColors[3]{~0u, ~0u, ~0u}; // rows of the extended palettes
    // Rows of tile memory that the texture lacks, and those for which it is
    // known whether all of their pixels are opaque when seen as a bitmap
    u32 staleRows[32]{}, checked[32]{}, opaque[32]{};
    bool stale = false;
    // Whether the texture of tile memory holds banks, and the one on the screen
    bool film = false;
    u32 filmBank = 0;
    u32 colors[512];
    ~Strip() {
        if (fbo)
            glDeleteFramebuffers(1, &fbo);
        if (spriteFbo)
            glDeleteFramebuffers(1, &spriteFbo);
        if (cutoutFbo)
            glDeleteFramebuffers(1, &cutoutFbo);
        glDeleteTextures(8, textures);
    }
    bool Init(unsigned engine) {
        height = engine ? 256 : 1024;
        if (!images.Init(engine ? 256 : 512))
            return false;
        glGenTextures(8, textures);
        InitTexture(textures[0], 128, height);
        InitTexture(textures[1], 256, 2);
        InitTexture(textures[2], 256, 192);
        InitTexture(textures[3], 256, 192, GL_LUMINANCE);
        InitTexture(textures[5], 256, 192, GL_LUMINANCE);
        InitTexture(textures[4], 256, 192);
        InitTexture(textures[6], 256, 80);
        InitTexture(textures[7], 256, 192);
        glGenFramebuffers(1, &cutoutFbo);
        gpu_stats::Bind(cutoutFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, textures[7], 0);
        const GLenum cutout = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        glGenFramebuffers(1, &spriteFbo);
        gpu_stats::Bind(spriteFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, textures[2], 0);
        GLenum check = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        glGenFramebuffers(1, &fbo);
        gpu_stats::Bind(fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, textures[4], 0);
        GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        gpu_stats::Bind(0);
        return check == GL_FRAMEBUFFER_COMPLETE && status == GL_FRAMEBUFFER_COMPLETE &&
               cutout == GL_FRAMEBUFFER_COMPLETE;
    }
};
// Display capture of engine A blended into the VRAM bank that it displays,
// which games use for motion trails. The bank stays in a texture until the
// CPU can see it again.
struct Trail {
    static constexpr char source[] = R"(
#ifdef GL_FRAGMENT_PRECISION_HIGH
precision highp float;
#else
precision mediump float;
#endif
uniform sampler2D now, before;
uniform vec4 mode;
void main(){
    vec2 uv=gl_FragCoord.xy/vec2(256.,192.);
    vec3 c=floor(texture2D(before,uv).rgb*255.+0.5);
    if(mode.x==0.) {
        vec3 a=floor(floor(texture2D(now,uv).rgb*255.+0.5)*0.5);
        c=2.*min(vec3(31.),floor((a*mode.y+c*0.5*mode.z+8.)*.0625));
    } else if(mode.x==1.) c+=floor((63.-c)*mode.y*.0625);
    else c-=floor((c*mode.y+15.)*.0625);
    gl_FragColor=vec4(c/255.,1.)+.0005;
}
)";
    // Two images that take turns, and the displayed one with brightness
    GLuint program = 0, textures[3]{}, fbo[3]{};
    GLint mode = -1;
    unsigned current = 0, shown = 0;
    int bank = -1;           // valid contents
    bool active = false;     // engine A shows them in this frame
    bool capture = false;    // and adds its own layers
    bool pending = false;
    u32 weights[2]{};
    u16 brightness = 0;
    ~Trail() {
        if (program)
            glDeleteProgram(program);
        glDeleteFramebuffers(3, fbo);
        glDeleteTextures(3, textures);
    }
    bool Init() {
        program = guard::Link("trail", vs, source, {"pos"});
        if (!program)
            return false;
        glUseProgram(program);
        glUniform1i(glGetUniformLocation(program, "now"), 0);
        glUniform1i(glGetUniformLocation(program, "before"), 1);
        mode = glGetUniformLocation(program, "mode");
        glGenTextures(3, textures);
        glGenFramebuffers(3, fbo);
        bool ok = mode >= 0;
        for (int i = 0; i < 3; i++) {
            InitTexture(textures[i], 256, 192);
            gpu_stats::Bind(fbo[i]);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, textures[i], 0);
            ok &= glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        }
        gpu_stats::Bind(0);
        return ok && glGetError() == GL_NO_ERROR;
    }
    void Load(GPU &gpu, unsigned from) {
        std::unique_ptr<u32[]> image(new u32[256 * 192]);
        const u16 *src = reinterpret_cast<const u16 *>(gpu.VRAM[from]);
        for (unsigned i = 0; i < 256 * 192; i++) {
            const u32 c = src[i];
            image[i] = (c & 31) << 1 | (c & 992) << 4 | (c & 31744) << 7 | 0xff000000;
        }
        glBindTexture(GL_TEXTURE_2D, textures[current]);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 192, GL_RGBA, GL_UNSIGNED_BYTE, image.get());
        gpu.VRAMDirty[from].Clear();
        bank = from;
    }
    void Store(GPU &gpu) {
        const int to = bank;
        bank = -1;
        active = pending = false;
        if (to < 0 || guard::Lost())
            return;
        std::unique_ptr<u32[]> image(new u32[256 * 192]);
        gpu_stats::Bind(fbo[current]);
        glReadPixels(0, 0, 256, 192, GL_RGBA, GL_UNSIGNED_BYTE, image.get());
        gpu_stats::Bind(0);
        u16 *dst = reinterpret_cast<u16 *>(gpu.VRAM[to]);
        for (unsigned i = 0; i < 256 * 192; i++) {
            const u32 c = image[i];
            dst[i] = (c >> 1 & 31) | (c >> 4 & 992) | (c >> 7 & 31744) | 0x8000;
        }
        for (unsigned i = 0; i < 256 * 192 * 2 / VRAMDirtyGranularity; i++)
            gpu.VRAMDirty[to][i] = true;
        gpu.PendingLayers = 15;
    }
    // Decides at the first line of a frame.
    void Begin(GPU &gpu) {
        const auto &q = gpu.GPU2D_A;
        const u32 d = q.DispCnt, cnt = gpu.CaptureCnt, from = d >> 18 & 3;
        active = pending = false;
        capture = gpu.CaptureEnable;
        bool fits = program && !guard::Lost() && q.Enabled && !q.ForcedBlank && gpu.ScreensEnabled &&
                    (d >> 16 & 3) == 2 && (gpu.VRAMMap_LCDC & 1 << from) && !(d & 0xe000) && !(q.LayerEnable & 16);
        if (capture) // whole image, engine A over the displayed bank
            fits &= (cnt >> 20 & 3) == 3 && (cnt >> 30 & 1) && !(cnt & 0x030c0000) && (cnt >> 16 & 3) == from;
        else
            fits &= bank == int(from);
        if (!fits) {
            if (bank >= 0)
                Store(gpu);
            return;
        }
        if (bank >= 0 && bank != int(from))
            Store(gpu);
        if (bank < 0 || gpu.VRAMDirty[from].Begin() != gpu.VRAMDirty[from].End())
            Load(gpu, from);
        weights[0] = std::min<u32>(cnt & 31, 16);
        weights[1] = std::min<u32>(cnt >> 8 & 31, 16);
        brightness = gpu.MasterBrightnessA;
        active = pending = true;
    }
    void Pass(GLuint to, GLuint now, GLuint before, float kind, float a, float b, unsigned rows = 192) {
        gpu_stats::Bind(to);
        glViewport(0, 0, 256, rows);
        glDisable(GL_DITHER);
        if (rows == 192) {
            glClearColor(0, 0, 0, 0);
            glClear(GL_COLOR_BUFFER_BIT);
        }
        glUseProgram(program);
        glUniform4f(mode, kind, a, b, 0);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, before);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, now);
        static constexpr float rect[] = {-1, -1, 1, -1, -1, 1, 1, 1};
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, rect);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
    // The game left the mode in the middle of a frame. The rows above
    // have shown the bank, the CPU takes over from here.
    void Abort(GPU &gpu, GLuint target, unsigned rows) {
        if (rows && !guard::Lost()) {
            const unsigned tint = brightness >> 14, level = std::min(16, int(brightness & 31));
            const bool up = tint == 1;
            Pass(target, textures[current], textures[current], up ? 1 : 2, up || tint == 2 ? level : 0, 0, rows);
        }
        Store(gpu);
    }
    // The screen shows the bank as it was before this frame's capture.
    void Finish(GLuint composed) {
        if (!pending)
            return;
        pending = false;
        guard::Use use(guard::Feedback);
        shown = current;
        const unsigned tint = brightness >> 14, level = std::min(16, int(brightness & 31));
        if ((tint == 1 || tint == 2) && level) {
            Pass(fbo[2], textures[current], textures[current], float(tint), float(level), 0);
            shown = 2;
        }
        if (capture) {
            Pass(fbo[current ^ 1], composed, textures[current], 0, float(weights[0]), float(weights[1]));
            current ^= 1;
        }
    }
};
// Full captures of engine A that stay on the GPU. Games show 3D on both
// screens this way: one bank receives the picture of a frame, while the
// other engine displays the bank of the frame before as a bitmap or as
// bitmap objects. The textures hold colors like the output of 3D in DS units,
// not the bytes of the bank: the phone changes some bytes when a shader packs
// two channels into one, and a picture without packing takes less work.
struct Captures {
    static constexpr char source[] = R"(
#ifdef GL_FRAGMENT_PRECISION_HIGH
precision highp float;
#else
precision mediump float;
#endif
uniform sampler2D image;
uniform float kind;
void main(){
    vec4 t=floor(texture2D(image,gl_FragCoord.xy/vec2(256.,192.))*255.+.5);
    float a=31.;
    if(kind>.5) {
        a=kind>1.5&&kind<2.5?t.a:floor(t.a*.125);
        if(kind>2.5) t.rgb=a>30.5?floor(t.rgb*.25):min(vec3(63.),floor(t.rgb*(63.75/max(t.a,1.))+.5));
        else if(kind<1.5) t.rgb=floor(t.rgb*.25);
    }
    gl_FragColor=vec4(floor(t.rgb*.5)*2.,a>.5?31.:0.)/255.+.0005;
}
)";
    static constexpr unsigned Rows = 192;
    GLuint program = 0, textures[4]{}, fbo[4]{};
    GLint kind = -1;
    u32 held = 0;  // banks whose VRAM is out of date
    int bank = -1; // destination in this frame
    bool only3D = false, tinted = false;
    u16 brightness = 0;
    ~Captures() {
        if (program)
            glDeleteProgram(program);
        glDeleteFramebuffers(4, fbo);
        glDeleteTextures(4, textures);
    }
    bool Init() {
        program = guard::Link("capture", vs, source, {"pos"});
        if (!program)
            return false;
        glUseProgram(program);
        glUniform1i(glGetUniformLocation(program, "image"), 0);
        kind = glGetUniformLocation(program, "kind");
        return kind >= 0 && glGetError() == GL_NO_ERROR;
    }
    void Grab(unsigned to, GLuint image, int encoding, unsigned rows) {
        if (!fbo[to]) {
            glGenTextures(1, &textures[to]);
            InitTexture(textures[to], 256, Rows);
            glGenFramebuffers(1, &fbo[to]);
            gpu_stats::Bind(fbo[to]);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, textures[to], 0);
        } else
            gpu_stats::Bind(fbo[to]);
        glViewport(0, 0, 256, rows);
        glDisable(GL_DITHER);
        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);
        glUseProgram(program);
        glUniform1f(kind, float(encoding));
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, image);
        static constexpr float rect[] = {-1, -1, 1, -1, -1, 1, 1, 1};
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, rect);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
    // Writes the picture into the bank for the CPU and the tile textures
    void Store(GPU &gpu, unsigned from, unsigned rows = Rows) {
        held &= ~(1u << from);
        if (guard::Lost() || !rows)
            return;
        std::unique_ptr<u32[]> image(new u32[256 * rows]);
        gpu_stats::Bind(fbo[from]);
        glReadPixels(0, 0, 256, rows, GL_RGBA, GL_UNSIGNED_BYTE, image.get());
        gpu_stats::Bind(0);
        u16 *to = reinterpret_cast<u16 *>(gpu.VRAM[from]);
        for (unsigned i = 0; i < 256 * rows; ++i) {
            const u32 c = image[i];
            to[i] = (c >> 1 & 31) | (c >> 4 & 992) | (c >> 7 & 31744) | (c >> 24 ? 0x8000 : 0);
        }
        gpu.VRAMDirty[from].SetRange(0, Rows);
        gpu.PendingLayers = 15;
        ++profile::sample.reads;
    }
};
struct Mixer {
    GPU &gpu;
    Trail trail;
    Captures captures;
    // The second one knows windows, mosaic and extended palettes.
    layers::Program programs[layers::Kinds][2][layers::Groups];
    // Engine B often receives the same map every VBlank. Compare only
    // dirty rows against the last uploaded image, including remaps.
    u32 mirror[32768];
    bool mirrored = false;
    bool swap = false;
    Strip side[2];
    SpriteBatch batch;
    bool hardwareObj = false;
    u32 fallbackSeen = 0;
    VRAMTrackingSet<512 * 1024, 16 * 1024> filmRows; // all four banks in a row
    explicit Mixer(GPU &g) : gpu(g) {}
    bool Init() {
        for (unsigned i = 0; i < layers::Kinds; ++i)
            for (unsigned full = 0; full < 2; ++full)
                for (unsigned group = 0; group < (i == layers::Objects ? layers::Groups : 1u); ++group)
                    if (!programs[i][full][group].Init(i, full))
                        return false;
        if (!side[0].Init(0) || !side[1].Init(1))
            return false;
        hardwareObj = batch.Init();
        if (glGetError() != GL_NO_ERROR)
            return false;
        if (!trail.Init()) {
            glGetError();
            glDeleteProgram(trail.program);
            trail.program = 0;
        }
        if (!captures.Init()) {
            glGetError();
            glDeleteProgram(captures.program);
            captures.program = 0;
        }
        return true;
    }
    // Kind of the shader for a layer other than 3D
    static unsigned Kind(const Registers &q, unsigned i) {
        const u16 cnt = q.bg[i];
        if (!(q.affine & 1 << i))
            return cnt & 128 ? layers::Text256 : layers::Text16;
        if (q.flat & 1 << i)
            return layers::Affine;
        return !(cnt & 128) ? layers::Extended : cnt & 4 ? layers::Bitmap16 : layers::Bitmap8;
    }
    static bool Bit(const u32 *bits, unsigned n) { return bits[n / 32] >> (n & 31) & 1; }
    // The first row of an unscaled bitmap with a width of 256 pixels and 16
    // bits each, or -1
    static int PlainBitmap(const Registers &q, unsigned i) {
        const u16 cnt = q.bg[i];
        if (i < 2 || !(q.affine & 1 << i) || Kind(q, i) != layers::Bitmap16 || cnt >> 14 != 1 || (q.mosaic & 1 << i))
            return -1;
        const auto &m = q.matrix[i - 2];
        if (m.a != 256 || m.b || m.c || m.d != 256 || m.ox >> 8 || m.oy < 0)
            return -1;
        return ((cnt & 0x1f00) >> 3) + (m.oy >> 8);
    }
    // Whether a layer hides everything below it in the rows of the batch.
    // Films switch between two bitmaps this way.
    bool Covers(unsigned engine, unsigned i) {
        auto &s = side[engine];
        const auto &q = s.reg;
        const int first = PlainBitmap(q, i);
        if (first < 0 || (q.disp & 0xe000) || ((q.blend >> 6 & 3) == 1 && (q.blend & 1 << i)))
            return false;
        const int skip = q.matrix[i - 2].oy >> 8;
        if (skip + s.to > 256 || first - skip + 256 > int(s.height) || captures.held)
            return false;
        const u8 *mem = engine ? gpu.VRAMFlat_BBG : gpu.VRAMFlat_ABG;
        for (unsigned row = first + s.from; row < first + s.to; ++row) {
            if (!Bit(s.checked, row)) {
                const u32 *p = reinterpret_cast<const u32 *>(mem + 512 * row);
                u32 all = 0x80008000;
                for (unsigned x = 0; x < 128 && all == 0x80008000; x += 8)
                    all &= p[x] & p[x + 1] & p[x + 2] & p[x + 3] & p[x + 4] & p[x + 5] & p[x + 6] & p[x + 7];
                s.checked[row / 32] |= 1u << (row & 31);
                s.opaque[row / 32] &= ~(1u << (row & 31));
                s.opaque[row / 32] |= u32(all == 0x80008000) << (row & 31);
            }
            if (!Bit(s.opaque, row))
                return false;
        }
        return true;
    }
    // Layers of the batch that something can be seen of
    unsigned Visible(unsigned engine) {
        const auto &q = side[engine].reg;
        const unsigned on = q.enable & 15 & ~(!engine && (q.disp & 8));
        unsigned seen = q.enable;
        for (unsigned i = 2; i < 4; ++i) {
            if (!(on & 1 << i))
                continue;
            unsigned below = 0;
            for (unsigned k = 0; k < 4; ++k)
                if (k != i && (q.enable & 1 << k) && ((q.bg[k] & 3) > (q.bg[i] & 3) || ((q.bg[k] & 3) == (q.bg[i] & 3) && k > i)))
                    below |= 1 << k;
            if (below && Covers(engine, i))
                seen &= ~below;
        }
        return seen;
    }
    // Whether the lines of the batch need tile memory that is about to change
    bool Reads(unsigned engine, const u32 *rows) { return Reads(engine, side[engine].reg, rows, Visible(engine)); }
    bool Reads(unsigned engine, const Registers &q, const u32 *rows, unsigned shown) {
        const auto &s = side[engine];
        const auto any = [&](unsigned first, unsigned count) {
            for (unsigned n = 0; n < count; ++n)
                if (Bit(rows, (first + n) & (s.height - 1)))
                    return true;
            return false;
        };
        for (unsigned i = 0; i < 4; ++i) {
            if (!(shown & 1 << i) || (!i && !engine && (q.disp & 8)) || q.picture[i])
                continue;
            const u16 cnt = q.bg[i];
            const unsigned size = cnt >> 14, kind = Kind(q, i);
            const unsigned tiles = (((cnt & 60) << 12) + (engine ? 0 : (q.disp & 0x07000000) >> 8)) >> 9;
            const unsigned map = (((cnt & 0x1f00) << 3) + (engine ? 0 : (q.disp & 0x38000000) >> 11)) >> 9;
            bool hit;
            if (const int first = PlainBitmap(q, i); first >= 0 && s.from != s.to && (q.matrix[i - 2].oy >> 8) + s.to <= 256)
                hit = any(first + s.from, s.to - s.from);
            else if (kind == layers::Bitmap8 || kind == layers::Bitmap16) {
                static constexpr u16 rows8[] = {32, 128, 256, 512};
                hit = any((cnt & 0x1f00) >> 3, rows8[size] << (kind == layers::Bitmap16));
            } else if (kind == layers::Affine)
                hit = any(tiles, 32) || any(map, std::max(1, 1 << (2 * size) >> 1));
            else if (kind == layers::Extended)
                hit = any(tiles, 128) || any(map, 1 << (2 * size));
            else
                hit = any(tiles, kind == layers::Text256 ? 128 : 64) || any(map, 4 << (size > 0) << (size == 3));
            if (hit)
                return true;
        }
        return false;
    }
    // Composes the rows of a batch in the texture of the engine.
    void Compose(unsigned engine) {
        auto &s = side[engine];
        const auto &q = s.reg;
        const bool window = q.disp & 0xe000, scene = !engine && (q.enable & 1) && (q.disp & 8);
        gpu_stats::Bind(s.fbo);
        glViewport(0, 0, 256, 192);
        glDisable(GL_DITHER);
        glDisable(GL_BLEND);
        Area area;
        area.Fill();
        const Shape shape(area, s.from, s.to);
        const unsigned tint = q.brightness >> 14, level = std::min(16, int(q.brightness & 31));
        const unsigned mode = q.blend >> 6 & 3, firsts = q.blend & 63, seconds = q.blend >> 8 & 63;
        const float eva = q.eva / 16.f, evb = q.evb / 16.f, evy = q.evy / 16.f;
        // Programs of the rarer groups are built when they are first needed.
        layers::Values values;
        unsigned chosenKind = 0;
        bool chosenFull = false;
        auto use = [&](unsigned group) {
            auto &program = programs[chosenKind][chosenFull][group];
            if (!program.name && !program.Init(chosenKind, chosenFull))
                return;
            program.Use(values);
        };
        auto select = [&](unsigned kind, bool full) {
            chosenKind = kind;
            chosenFull = full;
            values.Set(layers::Pitch, 1.f / s.height);
        };
        auto clear = [&](u32 color, bool second) {
            const float r = (color & 63) / 255.f, g = (color >> 8 & 63) / 255.f, b = (color >> 16 & 63) / 255.f;
            // The first batch of a frame clears everything, as the others follow.
            if (!s.from) {
                glClearColor(r, g, b, second);
                glClear(GL_COLOR_BUFFER_BIT);
                return;
            }
            select(layers::Flat, false);
            values.Set(layers::Tone, 0, 1, second);
            values.Set(layers::Part, 1);
            use(layers::Plain);
            glEnable(GL_BLEND);
            glBlendColor(r, g, b, 0);
            glBlendFuncSeparate(GL_CONSTANT_COLOR, GL_ZERO, GL_ONE, GL_ZERO);
            shape.Bind();
            shape.Draw();
            glDisable(GL_BLEND);
        };
        if ((tint == 1 || tint == 2) && level == 16)
            return clear(tint == 1 ? 0x3f3f3f : 0, false);

        // Textures. Every layer shader uses the same units.
        u8 solid = 0, semi = 0;
        if (q.enable & 16) {
            glActiveTexture(GL_TEXTURE2);
            glBindTexture(GL_TEXTURE_2D, s.textures[2]);
            if (s.gpuObj) {
                solid = s.solid;
                semi = s.semi;
            } else {
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, s.from, 256, s.to - s.from, GL_RGBA, GL_UNSIGNED_BYTE,
                                s.obj[s.from]);
                for (const u32 *p = s.obj[s.from], *end = s.obj[s.to]; p < end; ++p)
                    if (*p & 0x40000)
                        (*p >> 31 ? semi : solid) |= 1 << (*p >> 16 & 3);
            }
        }
        if (window) {
            glActiveTexture(GL_TEXTURE3);
            glBindTexture(GL_TEXTURE_2D, s.textures[s.mask ? 5 : 3]);
            if (auto &m = s.masks[s.mask]; m.first < m.last) {
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, m.first, 256, m.last - m.first, GL_LUMINANCE, GL_UNSIGNED_BYTE,
                                m.rows[m.first]);
                profile::sample.auxBytes += 256 * (m.last - m.first);
                m.first = 192;
                m.last = 0;
            }
            glActiveTexture(GL_TEXTURE6);
            glBindTexture(GL_TEXTURE_2D, s.textures[7]);
        }
        if (q.full) {
            glActiveTexture(GL_TEXTURE5);
            glBindTexture(GL_TEXTURE_2D, s.textures[6]);
        }
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, s.textures[1]);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, s.textures[0]);
        gpu_stats::Bind(s.fbo);
        shape.Bind();
        const Shape *now = &shape;

        // What is known about the alpha of the target
        enum { No, Yes, Mixed } below = (seconds & 32) ? Yes : No;
        enum Blend { None, Constant, Pixel };
        const float gain = mode == 2 || mode == 3 ? 1 - evy : 1, offset = mode == 2 ? 63 * evy / 255 : 0;
        auto quad = [&](unsigned group = layers::Plain) {
            use(group);
            now->Draw();
        };
        // Blends the current layer with what is below it, where that is a
        // second target. The other pixels are replaced.
        auto paint = [&](Blend blend, bool second, bool bright, float priority) {
            const float g = bright ? gain : 1, o = bright ? offset : 0;
            if (blend == None || below == No) {
                values.Set(layers::Tone, g, o, second, priority);
                values.Set(layers::Part, 1, 0, 0, 0);
                quad();
                return;
            }
            const bool pixel = blend == Pixel;
            auto weighted = [&](float alpha) {
                values.Set(layers::Tone, pixel ? 1 : eva, 0, alpha, priority);
                values.Set(layers::Part, pixel ? 0 : 1, pixel, pixel, 0);
            };
            glEnable(GL_BLEND);
            glBlendColor(0, 0, 0, evb);
            const GLenum rest = pixel ? GL_SRC_ALPHA : GL_CONSTANT_ALPHA;
            if (below == Yes && (!pixel || second)) {
                glBlendFuncSeparate(GL_ONE, rest, pixel ? GL_ZERO : GL_ONE, pixel ? GL_ONE : GL_ZERO);
                weighted(second);
                quad();
            } else {
                // Black out what must not shine through, add both shares,
                // then the rest of the layer over pixels which do not blend.
                weighted(0);
                glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_FALSE);
                glBlendFunc(GL_ZERO, GL_DST_ALPHA);
                quad(layers::Rest);
                glBlendFunc(GL_ONE, rest);
                quad(layers::Sum);
                glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
                glBlendFuncSeparate(GL_ONE_MINUS_DST_ALPHA, GL_ONE, GL_ONE, GL_ZERO);
                values.Set(layers::Tone, pixel ? g : 1 - eva, pixel ? o : 0, second, priority);
                values.Set(layers::Part, 1, pixel ? -1 : 0, 0, 0);
                quad(layers::Rest);
            }
            glDisable(GL_BLEND);
        };
        // Windows switch layers and effects per pixel.
        auto draw = [&](unsigned layer, Blend blend, bool full, float slot, float mx, float my, float priority = 0) {
            const bool second = seconds & layer, chosen = firsts & layer;
            const bool effect = chosen && (mode == 1 ? blend != Pixel : mode != 0);
            const Blend with = blend == Pixel ? Pixel : effect && mode == 1 ? Constant : None;
            if (full)
                values.Set(layers::Extra, slot, mx, my, 0);
            for (int on = 1; on >= 0; --on) {
                if (!on && !(window && effect))
                    break;
                if (full)
                    values.Set(layers::Gate, window ? layer : 0, window && effect ? on : -1, q.cutout, layer == 1 ? q.offset3D : 0);
                paint(on ? with : blend == Pixel ? Pixel : None, second, on && effect && mode != 1, priority);
            }
            if (below != Mixed && second != (below == Yes))
                below = Mixed;
        };

        // Captures look like 3D in DS units.
        auto showCapture = [&](unsigned bank) {
            glActiveTexture(GL_TEXTURE4);
            glBindTexture(GL_TEXTURE_2D, captures.textures[bank]);
            glActiveTexture(GL_TEXTURE0);
            select(layers::Scene, window);
            values.Set(layers::Map, 1, 0, 0, 0);
        };

        const bool bright = (mode == 2 || mode == 3) && (firsts & 32);
        u32 backdrop = s.colors[0] & 0x3f3f3f;
        if (bright && !window) {
            u32 c = 0;
            for (int i = 0; i < 24; i += 8) {
                const int v = backdrop >> i & 63;
                c |= u32(mode == 2 ? v + (63 - v) * q.evy / 16 : v - (v * q.evy + 7) / 16) << i;
            }
            backdrop = c;
        }
        clear(backdrop, seconds & 32);
        if (bright && window) {
            // The backdrop itself has no window bit. Test the effect bit.
            select(layers::Flat, true);
            values.Set(layers::Extra, -1, 1, 1, 0);
            values.Set(layers::Gate, 32, -1, q.cutout, 0);
            values.Set(layers::Part, 1, 0, 0, 0);
            values.Set(layers::Tone, 1, offset, 0, 0);
            glEnable(GL_BLEND);
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_FALSE);
            glBlendColor(0, 0, 0, gain);
            glBlendFunc(GL_ONE, GL_CONSTANT_ALPHA);
            quad();
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            glDisable(GL_BLEND);
        }
        const unsigned visible = Visible(engine);
        for (int priority = 3; priority >= 0; --priority) {
            for (int i = 3; i >= 0; --i) {
                const u16 cnt = q.bg[i];
                if (!(visible & 1 << i) || (cnt & 3) != priority)
                    continue;
                if (!i && scene) {
                    const bool full = window || q.offset3D;
                    glActiveTexture(GL_TEXTURE4);
                    glBindTexture(GL_TEXTURE_2D, raster::Texture());
                    glActiveTexture(GL_TEXTURE0);
                    select(layers::Scene, full);
                    values.Set(layers::Map, raster::Encoding(), 0, 0, 0);
                    draw(1, Pixel, full, -1, 1, 1);
                    continue;
                }
                const float tiles = (((cnt & 60) << 12) + (engine ? 0 : (q.disp & 0x07000000) >> 8)) >> 9;
                const float map = (((cnt & 0x1f00) << 3) + (engine ? 0 : (q.disp & 0x38000000) >> 11)) >> 9;
                const bool matrix = q.affine & 1 << i, plain = q.flat & 1 << i, wide = cnt & 128;
                const bool mosaic = q.mosaic & 1 << i, colors = (q.disp & 0x40000000) && !plain && matrix != wide;
                const bool full = window || mosaic || colors;
                const int slot = i < 2 && (cnt & 0x2000) ? i + 2 : i, size = cnt >> 14;
                if (q.picture[i]) {
                    showCapture(q.picture[i] - 1);
                    draw(1 << i, None, window, -1, 1, 1);
                    continue;
                }
                select(Kind(q, i), full);
                if (matrix) {
                    const auto &m = q.matrix[i - 2];
                    static constexpr float k = 1.f / 256;
                    if (wide && !plain) {
                        static constexpr int widths[] = {128, 256, 512, 512}, heights[] = {128, 256, 256, 512};
                        const bool direct = cnt & 4;
                        values.Set(layers::Map, q.film, (cnt & 0x1f00) >> 3, cnt >> 13 & 1, 1 + direct);
                        values.Set(layers::Bounds, widths[size], heights[size]);
                    } else {
                        values.Set(layers::Map, tiles, map, cnt >> 13 & 1, (plain ? 32 : 16) >> size);
                        values.Set(layers::Bounds, 128 << size, 128 << size);
                    }
                    values.Set(layers::Origin, m.ox * k, m.oy * k, m.a * k, m.c * k);
                    values.Set(layers::Scroll, m.b * k, m.d * k);
                } else {
                    values.Set(layers::Map, tiles, map, size & 1 ? 4 : 0, size & 2 ? (size & 1 ? 8 : 4) : 0);
                    values.Set(layers::Scroll, q.x[i] & 511, q.y[i] & 511);
                }
                draw(1 << i, None, full, colors ? 16 + 16 * slot : -1, mosaic ? 1 + (q.mosaicSize & 15) : 1,
                     mosaic ? 1 + (q.mosaicSize >> 4) : 1);
            }
            if (q.picture[4] && s.pictures.priority == priority) {
                if (const Shape objects(s.pictures.area, s.from, s.to); objects.count) {
                    now = &objects;
                    now->Bind();
                    showCapture(q.picture[4] - 1);
                    draw(16, None, window, -1, 1, 1);
                    now = &shape;
                    now->Bind();
                }
            }
            for (int kind = 0; kind < 2; ++kind) {
                if (!((kind ? semi : solid) >> priority & 1))
                    continue;
                const Shape objects(s.gpuObj ? s.covers[kind][priority] : area, s.from, s.to);
                if (!objects.count)
                    continue;
                now = &objects;
                now->Bind();
                const bool full = window || (q.disp & 0x80000000);
                select(layers::Objects, full);
                values.Set(layers::Map, kind, 0, eva, evb);
                draw(16, kind ? Pixel : None, full, -1, 1, 1, priority);
                now = &shape;
                now->Bind();
            }
        }
        if ((tint == 1 || tint == 2) && level) {
            select(layers::Flat, false);
            values.Set(layers::Part, 1, 0, 0, 0);
            values.Set(layers::Tone, 1, tint == 1 ? 63 * level / 16.f / 255 : 0, 0, 0);
            glEnable(GL_BLEND);
            glBlendColor(0, 0, 0, 1 - level / 16.f);
            glBlendFunc(GL_ONE, GL_CONSTANT_ALPHA);
            quad();
            glDisable(GL_BLEND);
        }
    }
    void Flush(unsigned engine) {
        auto &s = side[engine];
        if (s.from == s.to)
            return;
        if (guard::Lost()) {
            s.from = s.to;
            return;
        }
        profile::Timer timer(profile::sample.mix);
        UploadTiles(engine);
        const auto &q = s.reg;
        bool window = q.disp & 0xe000, sprites = q.enable & 16,
             scene = !engine && (q.enable & 1) && (q.disp & 8);
        // A previous result is safe to retain only if the complete
        // frame has one register state, the GPU inputs are unchanged
        // and there is no per-line CPU mask or sprite payload.
        const u32 revision = scene ? raster::Revision() : 0;
        const bool complete = s.from == 0 && s.to == 192 && (!sprites || s.gpuObj);
        if (complete && s.reusable && revision == s.sceneRevision && EqualWords(q, s.retained) &&
            (!sprites || s.touched.Empty())) {
            ++profile::sample.reusedBatches;
            profile::sample.reusedRows += 192;
            profile::sample.lines2D += 192;
            s.from = s.to;
            return;
        }
        s.reusable = complete;
        if (complete) {
            s.touched.Clear();
            s.retained = q;
            s.sceneRevision = revision;
        }
        if (sprites && !s.gpuObj)
            profile::sample.auxBytes += 1024 * (s.to - s.from);
        guard::Use use(guard::Mixer);
        Compose(engine);
        ++profile::sample.batches;
        profile::sample.lines2D += s.to - s.from;
        s.from = s.to;
    }

    // Removes the rows whose bytes are only on the GPU from a set of changes.
    void DropHeld(const u32 *map, u64 *rows, unsigned pages) const {
        for (unsigned i = 0; captures.held && i < pages; ++i)
            if ((map[i] & captures.held) && (i & 7) < Captures::Rows / 32)
                rows[i / 2] &= ~(0xffffffffull << (i & 1) * 32);
    }
    // A bank that shares its place with another one needs the CPU.
    bool Separate(const u32 *map, unsigned pages) {
        if (!captures.held)
            return true;
        bool all = true;
        for (unsigned i = 0; i < pages; ++i)
            if (const u32 mask = map[i] & captures.held; mask && (map[i] & (map[i] - 1))) {
                captures.Store(gpu, __builtin_ctz(mask));
                all = false;
            }
        return all;
    }
    // The bank whose capture a layer shows in place, plus one
    unsigned Picture(const Registers &q, unsigned i, const u32 *map) {
        const int first = PlainBitmap(q, i);
        if (first < 0 || (first & 255) || (q.matrix[i - 2].oy >> 8) > 64)
            return 0;
        const u32 banks = map[first >> 5];
        return (banks & captures.held) && !(banks & (banks - 1)) ? __builtin_ctz(banks) + 1 : 0;
    }
    // Finds the layers that show captures and writes those captures back that
    // layers need in another form.
    void Pictures(unsigned engine, Registers &q, unsigned shown) {
        const u32 *map = engine ? gpu.VRAMMap_BBG : gpu.VRAMMap_ABG;
        for (unsigned bank = 0; bank < 4; ++bank) {
            for (unsigned i = 2; i < 4; ++i)
                q.picture[i] = shown >> i & 1 ? Picture(q, i, map) : 0;
            if (!(captures.held >> bank & 1))
                continue;
            u32 rows[32]{}, any = 0;
            for (unsigned page = 0; page < side[engine].height / 32; ++page)
                if ((map[page] >> bank & 1) && (page & 7) < Captures::Rows / 32)
                    any |= rows[page] = ~0u;
            if (any && Reads(engine, q, rows, shown))
                captures.Store(gpu, bank);
        }
    }
    // The same for objects, before their tiles are brought up to date
    void PrepareSprites(unsigned e) {
        const u32 *map = e ? gpu.VRAMMap_BOBJ : gpu.VRAMMap_AOBJ;
        const unsigned pages = e ? 8 : 16;
        u32 mapped = 0;
        for (unsigned i = 0; i < pages; ++i)
            mapped |= map[i];
        const auto &q = e ? gpu.GPU2D_B : gpu.GPU2D_A;
        if (!(mapped & captures.held) || !q.OBJEnable ||
            !((gpu.PendingLayers & 4u << e) || (gpu.OAMDirty & 1u << e) || q.DispCnt != side[e].disp))
            return;
        Separate(map, pages);
        for (u32 banks = batch.Others(reinterpret_cast<const u16 *>(gpu.OAM + 1024 * e), q.DispCnt, map, pages,
                                             captures.held); banks; banks &= banks - 1)
            captures.Store(gpu, __builtin_ctz(banks));
    }
    // The bank that receives the display capture of this frame
    void BeginCapture() {
        captures.bank = -1;
        captures.tinted = false;
        if (!gpu.CaptureEnable || trail.active)
            return;
        const u32 cnt = gpu.CaptureCnt, to = cnt >> 16 & 3;
        captures.only3D = cnt >> 24 & 1;
        captures.brightness = captures.only3D ? 0 : gpu.MasterBrightnessA;
        // Engine A or 3D alone, the whole screen, from the start of a bank
        if (captures.program && !guard::Lost() && !(cnt & 0x600c0000) && (cnt >> 20 & 3) == 3 &&
            (gpu.VRAMMap_LCDC & 1 << to) &&
            (captures.only3D ? raster::Target() && !gpu.GPU3D.RenderXPos && !gpu.GPU3D.AbortFrame
                             : !captures.brightness || trail.program))
            captures.bank = to;
        else if (captures.held & 1 << to)
            captures.Store(gpu, to);
    }
    // Master brightness follows the capture.
    void Tint(unsigned rows) {
        const unsigned kind = captures.brightness >> 14, level = std::min(16, int(captures.brightness & 31));
        if ((kind != 1 && kind != 2) || !level)
            return;
        guard::Use use(guard::Feedback);
        const GLuint image = side[0].textures[4];
        trail.Pass(trail.fbo[2], image, image, float(kind), float(level), 0, rows);
        captures.tinted = true;
    }
    // The CPU takes over at a row in the middle of a frame.
    void AbortCapture(unsigned rows) {
        const int to = captures.bank;
        captures.bank = -1;
        captures.held &= ~(1u << to);
        gpu.VRAMDirty[to].SetRange(0, Captures::Rows);
        gpu.PendingLayers = 15;
        if (!rows || guard::Lost())
            return;
        captures.Grab(to, side[0].textures[4], 0, rows);
        captures.Store(gpu, to, rows);
        Tint(rows);
        if (captures.tinted) {
            gpu_stats::Bind(trail.fbo[2]);
            glBindTexture(GL_TEXTURE_2D, side[0].textures[4]);
            glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, 256, rows);
            captures.tinted = false;
        }
    }
    void FinishCapture() {
        const int to = captures.bank;
        if (to < 0 || guard::Lost())
            return;
        if (!captures.only3D && side[0].to != 192)
            return AbortCapture(side[0].to);
        captures.bank = -1;
        guard::Use use(guard::Capture);
        const bool scene = captures.only3D;
        captures.Grab(to, scene ? raster::Texture() : side[0].textures[4], scene ? 1 + raster::Encoding() : 0,
                      Captures::Rows);
        captures.held |= 1u << to;
        for (auto &s : side)
            for (u8 shown : s.retained.picture)
                if (shown == to + 1)
                    s.reusable = false;
        gpu.VRAMDirty[to].SetRange(0, Captures::Rows);
        gpu.PendingLayers = 15;
        Tint(192);
    }
    // The CPU renders a line of this engine from VRAM.
    void Reclaim(unsigned engine) {
        if (!captures.held)
            return;
        u32 used = 0;
        if (engine) {
            for (unsigned i = 0; i < 8; ++i)
                used |= gpu.VRAMMap_BBG[i] | gpu.VRAMMap_BOBJ[i];
        } else {
            for (unsigned i = 0; i < 32; ++i)
                used |= gpu.VRAMMap_ABG[i] | gpu.VRAMMap_AOBJ[i / 2];
            if ((gpu.GPU2D_A.DispCnt >> 16 & 3) == 2)
                used |= 1u << (gpu.GPU2D_A.DispCnt >> 18 & 3);
        }
        for (used &= captures.held; used; used &= used - 1)
            captures.Store(gpu, __builtin_ctz(used));
    }
    // Window mask of a line. True if the texture needs the row again.
    bool Windows(unsigned e, unsigned y, const u8 *window) {
        auto &s = side[e];
        auto &q = e ? gpu.GPU2D_B : gpu.GPU2D_A;
        const u32 d = q.DispCnt;
        WindowKey key{};
        if (window)
            q.CalculateWindowMask(s.masks[s.mask].rows[y], window);
        else {
            // The horizontal state flips at the first and at the second
            // coordinate and stays for the next line.
            const auto range = [](u8 &active, const u8 *x) {
                const u32 k = (active & 1) ? 1u << 24 | u32(active & 2) << 15 | x[1] << 8 | x[0] : 0;
                active = (active & 1) | (x[0] > x[1] ? 2 : 0);
                return k;
            };
            key.layers = (q.WinCnt[0] & 63) | (q.WinCnt[1] & 63) << 8 | (q.WinCnt[2] & 63) << 16 |
                         ((d & 0x8000) ? 1u << 23 : 0) | 1u << 31;
            if (d & 0x2000)
                key.range[0] = range(q.Win0Active, q.Win0Coords);
            if (d & 0x4000)
                key.range[1] = range(q.Win1Active, q.Win1Coords);
            if (EqualWords(key, s.masks[s.mask].keys[y]))
                return false;
            if (!y) {
                Flush(e);
                s.reusable = false;
                s.mask ^= 1;
                if (EqualWords(key, s.masks[s.mask].keys[y]))
                    return true;
            }
            u8 *out = s.masks[s.mask].rows[y];
            memset(out, key.layers >> 16 & 255, 256);
            for (int i = 1; i >= 0; --i) {
                const u32 k = key.range[i];
                if (!k)
                    continue;
                const u32 x1 = k & 255, x2 = k >> 8 & 255, on = k >> 16 & 2;
                const u8 layers = key.layers >> (8 * i);
                if (x1 < x2) {
                    if (on)
                        memset(out, layers & 63, x1);
                    memset(out + x1, layers & 63, x2 - x1);
                } else {
                    if (on)
                        memset(out, layers & 63, x2);
                    if (x1 > x2)
                        memset(out + x1, layers & 63, 256 - x1);
                }
            }
        }
        auto &m = s.masks[s.mask];
        m.keys[y] = key;
        m.first = std::min(m.first, y);
        m.last = std::max(m.last, y + 1);
        s.reusable = false;
        return true;
    }
    template <typename B, typename O> void Colors(Strip &s, B &&bg, O &&obj) {
        for (auto i = bg.Begin(); i != bg.End(); i++)
            s.staleColors[(16 + *i) / 32] |= 1u << ((16 + *i) & 31);
        for (auto i = obj.Begin(); i != obj.End(); i++)
            s.staleColors[0] |= 1u << *i;
    }
    void UploadColors(unsigned e) {
        auto &s = side[e];
        if (!(s.staleColors[0] | s.staleColors[1] | (s.staleColors[2] & 0xffff)))
            return;
        Flush(e);
        s.reusable = false;
        const u16 *bg = reinterpret_cast<const u16 *>(e ? gpu.VRAMFlat_BBGExtPal : gpu.VRAMFlat_ABGExtPal);
        const u16 *obj = reinterpret_cast<const u16 *>(e ? gpu.VRAMFlat_BOBJExtPal : gpu.VRAMFlat_AOBJExtPal);
        glBindTexture(GL_TEXTURE_2D, s.textures[6]);
        u32 row[256];
        for (unsigned i = 0; i < 80; ++i) {
            if (!(s.staleColors[i / 32] >> (i & 31) & 1))
                continue;
            const u16 *from = i < 16 ? obj + 256 * i : bg + 256 * (i - 16);
            for (unsigned x = 0; x < 256; ++x) {
                const u32 c = from[x];
                row[x] = (c & 31) << 1 | (c & 992) << 4 | (c & 31744) << 7 | 0xff000000;
            }
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, i, 256, 1, GL_RGBA, GL_UNSIGNED_BYTE, row);
            profile::sample.auxBytes += 1024;
        }
        memset(s.staleColors, 0, sizeof(s.staleColors));
    }

    // Takes over changes of tile memory. A batch only ends here if one of its
    // lines needs the former contents.
    template <unsigned N, typename F>
    void Tiles(unsigned engine, NonStupidBitField<N> &dirty, F &&flatten) {
        static_assert(sizeof(dirty) == N / 8);
        auto &s = side[engine];
        const u32 *rows = reinterpret_cast<const u32 *>(&dirty);
        u32 any = 0;
        for (unsigned i = 0; i < N / 32; ++i)
            any |= rows[i];
        if (s.from != s.to && any && Reads(engine, rows))
            Flush(engine);
        // Rows of captures follow when their bank is written back.
        DropHeld(engine ? gpu.VRAMMap_BBG : gpu.VRAMMap_ABG, dirty.Data, N / 32);
        flatten();
        if (!any && s.known)
            return;
        for (unsigned i = 0; i < N / 32; ++i) {
            s.staleRows[i] |= s.known ? rows[i] : ~0u;
            s.checked[i] &= ~s.staleRows[i];
        }
        s.stale = true;
    }
    void UploadTiles(unsigned engine) {
        auto &s = side[engine];
        if (!s.stale)
            return;
        s.stale = false;
        const u8 *mem = engine ? gpu.VRAMFlat_BBG : gpu.VRAMFlat_ABG;
        bool bound = false;
        auto bind = [&] {
            if (!bound) {
                s.reusable = false;
                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, s.textures[0]);
                bound = true;
            }
        };
        auto cpu = [&](unsigned start, unsigned end) {
            if (engine) {
                u32 *old = mirror + 128 * start;
                if (mirrored && EqualPixels(old, mem + 512 * start, 128 * (end - start)))
                    return;
                memcpy(old, mem + 512 * start, 512 * (end - start));
            }
            bind();
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, start, 128, end - start, GL_RGBA, GL_UNSIGNED_BYTE,
                            mem + 512 * start);
            profile::sample.bgBytes += 512 * (end - start);
            profile::sample.tileRows += end - start;
        };
        for (unsigned row = 0; row < s.height;) {
            if (!(row & 31) && !s.staleRows[row / 32]) {
                row += 32;
                continue;
            }
            if (!Bit(s.staleRows, row)) {
                ++row;
                continue;
            }
            // Small gaps are cheaper than another call.
            unsigned end = row + 1;
            for (unsigned next = end; next < s.height && next <= end + 2; ++next)
                if (Bit(s.staleRows, next))
                    end = next + 1;
            cpu(row, end);
            row = end;
        }
        memset(s.staleRows, 0, sizeof(s.staleRows));
        if (engine)
            mirrored = true;
    }

    bool Sprites(unsigned e, bool moved, const u32 *rows) {
        auto &s = side[e];
        auto &q = e ? gpu.GPU2D_B : gpu.GPU2D_A;
        const u32 d = q.DispCnt;
        const u16 *oam = reinterpret_cast<const u16 *>(gpu.OAM + 1024 * e);
        auto show = [&](bool on) {
            if (s.gpuObj != on) {
                Flush(e);
                s.reusable = false;
                s.gpuObj = on;
            }
            return on;
        };
        auto soft = [&] {
            s.validObj = s.objTiles = false;
            return show(false);
        };
        if (!q.OBJEnable)
            return show(false);
        if (guard::Lost() || !hardwareObj || !gpu.ScreensEnabled ||
            ((d >> 16) & 3) != 1 ||
            (!e && (d & 8) && (q.LayerEnable & 1) && !raster::Target()))
            return soft();
        const u32 *map = e ? gpu.VRAMMap_BOBJ : gpu.VRAMMap_AOBJ;
        const unsigned pages = e ? 8 : 16;
        const u32 mask = 1 << e;
        const bool mosaic = q.OBJMosaicSize[0] | q.OBJMosaicSize[1];
        bool update = ((s.disp ^ d) & 0x80708070) || !s.validObj || s.sizedMosaic != mosaic;
        if (!update && (gpu.OAMDirty & mask))
            update = !EqualPixels(oam, s.oam, 256);
        gpu.OAMDirty &= ~mask;
        if (!update && !s.supported) {
            s.objTiles &= !moved;
            return false;
        }
        if (!update && !moved && s.objTiles)
            return show(true);
        const u32 clock = s.images.Clock();
        const int height = e ? 256 : 512;
        const u8 *data = e ? gpu.VRAMFlat_BOBJ : gpu.VRAMFlat_AOBJ;
        u32 mapped = 0;
        for (unsigned i = 0; i < pages; ++i)
            mapped |= map[i];
        const bool captured = (mapped & captures.held) || s.pictures.bank >= 0;
        // Without the rows of captures, see PrepareSprites()
        for (int page = 0; page < height / 32; ++page) {
            u32 left = !s.objTiles ? ~0u : moved ? rows[page] : 0;
            if ((map[page] & captures.held) && (page & 7) < int(Captures::Rows) / 32)
                left = 0;
            for (; left; left &= left - 1)
                s.images.Update(32 * page + __builtin_ctz(left), data);
        }
        const bool changed = s.images.Changed();
        s.objTiles = true;
        // Games write the same tiles again in each frame.
        if (!update && !changed && !captured)
            return show(true);
        Flush(e);
        const bool shown = s.gpuObj;
        if (update) {
            if (((s.disp ^ d) & 0x80708070) || ((s.disp | d) & 0x8000) || s.sizedMosaic != mosaic)
                s.touched.Fill();
            else
                SpriteBatch::Compare(s.touched, s.oam, oam);
            memcpy(s.oam, oam, 1024);
            s.disp = d;
            s.sizedMosaic = mosaic;
        }
        s.supported = batch.Build(s.oam, s.disp, s.sizedMosaic, map, pages, captures.held, s.images, clock);
        if (!s.supported) {
            s.gpuObj = s.objTiles = false;
            s.validObj = true;
            return false;
        }
        if (!shown)
            s.reusable = false;
        if (changed && (s.disp & 0x8000))
            s.touched.Fill();
        s.touched.Add(batch.changed);
        if (captured) {
            s.touched.Add(s.pictures.area);
            s.touched.Add(batch.pictures.area);
        }
        {
            guard::Use use(guard::Sprites);
            batch.Draw(s.spriteFbo, s.images, height, 0, batch.visible);
            if (s.disp & 0x8000)
                batch.Draw(s.cutoutFbo, s.images, height, batch.visible, batch.runs.size());
        }
        memcpy(s.covers, batch.covers, sizeof(s.covers));
        s.pictures = batch.pictures;
        s.solid = batch.solid;
        s.semi = batch.semi;
        s.validObj = s.gpuObj = s.objTiles = true;
        return true;
    }
    // A line of engine A that shows a bank of memory as it is, as films do.
    // The bank is drawn as a bitmap layer whose texture holds the four banks.
    bool Film(unsigned y) {
        auto &s = side[0];
        const auto &q = gpu.GPU2D_A;
        const u32 bank = q.DispCnt >> 18 & 3;
        if ((q.DispCnt >> 16 & 3) != 2 || y >= 192 || y != gpu.VCount || swap != gpu.ScreenSwap ||
            !gpu.ScreensEnabled || gpu.CaptureEnable || captures.held || !(gpu.VRAMMap_LCDC & 1u << bank))
            return false;
        Registers next{};
        next.disp = 5;
        next.enable = next.affine = 4;
        next.bg[2] = 0x4084 | bank << 11;
        next.matrix[0].a = next.matrix[0].d = 256;
        next.film = true;
        next.brightness = gpu.MasterBrightnessA;
        if (s.to != y || !EqualWords(s.reg, next))
            Flush(0);
        if (!s.film || s.filmBank != bank || (gpu.PendingLayers & 1)) {
            u32 map[32];
            for (unsigned i = 0; i < 32; ++i)
                map[i] = gpu.VRAMMap_LCDC & 1u << i / 8;
            if (!s.film) {
                filmRows.Reset();
                memset(s.staleRows, 0, sizeof(s.staleRows));
            }
            const auto dirty = filmRows.DeriveState(map, gpu);
            const u32 *rows = reinterpret_cast<const u32 *>(dirty.Data);
            // Lines that were shown before the change keep the former contents.
            for (unsigned row = bank * 256 + s.from; s.from != s.to && row < bank * 256 + s.to; ++row)
                if (Bit(rows, row)) {
                    Flush(0);
                    break;
                }
            for (unsigned i = 0; i < 32; ++i)
                s.staleRows[i] |= rows[i];
            bool bound = false;
            for (unsigned row = bank * 256, last = row + 192; row < last;) {
                if (!Bit(s.staleRows, row)) {
                    ++row;
                    continue;
                }
                unsigned end = row;
                for (; end < last && Bit(s.staleRows, end); ++end)
                    s.staleRows[end / 32] &= ~(1u << (end & 31));
                if (!bound) {
                    bound = true;
                    s.reusable = false;
                    glActiveTexture(GL_TEXTURE0);
                    glBindTexture(GL_TEXTURE_2D, s.textures[0]);
                }
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, row, 128, end - row, GL_RGBA, GL_UNSIGNED_BYTE,
                                gpu.VRAM[bank] + 512 * (row & 255));
                profile::sample.bgBytes += 512 * (end - row);
                row = end;
            }
            gpu.PendingLayers &= ~1u;
            s.film = true;
            s.filmBank = bank;
        }
        // The layers have to take over their memory and palettes again.
        s.stale = s.known = s.fresh = false;
        memset(s.staleColors, 255, sizeof(s.staleColors));
        gpu.PaletteDirty &= ~0x33u;
        s.tiled = true;
        s.steady = !(q.LayerEnable & 16); // objects are latched one line ahead
        if (s.from == s.to) {
            s.from = y;
            s.reg = next;
        }
        s.to = y + 1;
        s.rendered[y] = 1;
        s.used = true;
        return true;
    }
    bool Line(unsigned e, unsigned y, const u32 *obj, const u8 *window) {
        auto &s = side[e];
        auto &q = e ? gpu.GPU2D_B : gpu.GPU2D_A;
        if (!e && !y) {
            if (captures.held & 1u << (q.DispCnt >> 18 & 3) && (q.DispCnt >> 16 & 3) == 2)
                Reclaim(0);
            trail.Begin(gpu);
            BeginCapture();
        }
        const bool feeding = !e && trail.active;
        const u32 d = q.DispCnt, layer = q.LayerEnable;
        if (!e && !feeding && Film(y))
            return true;
        const bool bg3 = !e && (layer & 1) && (d & 8);
        const u32 mode = d & 7;
        static constexpr u8 matrices[] = {0, 8, 12, 8, 12, 12, 0, 0}, plain[] = {0, 8, 12, 0, 4, 0, 0, 0};
        const unsigned ext = layer & matrices[mode], flat = layer & plain[mode];
        const bool grabbing = !e && captures.bank >= 0;
        // Extended affine calculations must preserve the 8.8 fractional
        // bits up to the final floor, even when the reference wraps.
        // Device writes and display capture must see CPU pixels in time for DMA.
        bool ok = y < 192 && y == gpu.VCount && swap == gpu.ScreenSwap && gpu.ScreensEnabled &&
                  (e || !gpu.CaptureEnable || feeding || grabbing) && q.Enabled && !q.ForcedBlank &&
                  ((d >> 16) & 3) == (feeding ? 2 : 1) &&
                  mode < 6 && (s.gpuObj || !(layer & 16) || !q.OBJMosaicSize[0]) &&
                  (!bg3 || (raster::Target() && !gpu.GPU3D.AbortFrame));
        bool full = flat || (bg3 && gpu.GPU3D.RenderXPos) || ((d & 0x80000000) && (layer & 16)) ||
                    ((d & 0x8000) && s.gpuObj);
        unsigned mosaic = 0;
        for (unsigned i = 0; i < 4; i++) {
            if (!(layer & (1 << i)) || (!i && bg3))
                continue;
            // Extended palettes apply to 256-color text and to extended
            // tile maps. Bitmaps and 16-color text ignore the enable bit.
            const bool tiles = ext & (1 << i) ? !(q.BGCnt[i] & 128) : q.BGCnt[i] & 128;
            full |= (d & 0x40000000) && tiles && !(flat & (1 << i));
            if ((q.BGCnt[i] & 64) && (q.BGMosaicSize[0] | q.BGMosaicSize[1])) {
                mosaic |= 1 << i;
                full = true;
            }
        }
        if (s.film) {
            Flush(e);
            s.film = false;
        }
        if (!ok) {
            Flush(e);
            if (grabbing && !captures.only3D)
                AbortCapture(y);
            Reclaim(e);
            memset(s.staleColors, 255, sizeof(s.staleColors));
            if (feeding)
                trail.Abort(gpu, s.fbo, y);
            const unsigned why =
                gpu.CaptureEnable                                                            ? 0
                : !q.Enabled || q.ForcedBlank || !gpu.ScreensEnabled                         ? 1
                : y != gpu.VCount || swap != gpu.ScreenSwap                                  ? 2
                : bg3 && (!raster::Target() || gpu.GPU3D.AbortFrame) ? 3
                : ((d >> 16) & 3) != 1 || mode > 5                                           ? 4
                                                                                             : 5;
            ++profile::sample.reason2D[why];
            // One line per cause and per BG mode and display source.
            const u32 seen = 1u << (why == 4 ? 8 + (d & 7) + ((d >> 16) & 1) * 8 : why);
            if (!(fallbackSeen & seen)) {
                fallbackSeen |= seen;
                RDebug::Printf("melonDS cpu2d reason=%u f=%u e=%u y=%u disp=%x layers=%x", why,
                               profile::frame, e, y, d, layer);
            }
            s.fresh = s.known = s.reusable = s.steady = false;
            return false;
        }
        s.steady = !(layer & 16) || s.gpuObj;
        Registers next{};
        next.disp = d;
        next.enable = layer;
        memcpy(next.bg, q.BGCnt, 8);
        memcpy(next.x, q.BGXPos, 8);
        memcpy(next.y, q.BGYPos, 8);
        next.blend = q.BlendCnt;
        next.eva = q.EVA;
        next.evb = q.EVB;
        next.evy = q.EVY;
        next.brightness = e                                             ? gpu.MasterBrightnessB
                          : feeding || (grabbing && !captures.only3D) ? 0
                                                                      : gpu.MasterBrightnessA;
        next.affine = ext;
        next.flat = flat;
        next.full = full;
        next.cutout = q.WinCnt[3] & 63;
        next.mosaic = mosaic;
        next.mosaicSize = mosaic ? q.BGMosaicSize[0] | q.BGMosaicSize[1] << 4 : 0;
        next.offset3D = bg3 ? s16(gpu.GPU3D.RenderXPos << 7) >> 7 : 0;
        for (unsigned i = 2; i < 4; ++i) {
            if (!(ext & (1 << i)))
                continue;
            auto &m = next.matrix[i - 2];
            m.a = q.BGRotA[i - 2];
            m.b = q.BGRotB[i - 2];
            m.c = q.BGRotC[i - 2];
            m.d = q.BGRotD[i - 2];
            // With mosaic the reference point stays at the first line.
            const int row = (q.BGCnt[i] & 64) ? int(q.BGMosaicLine) : int(y);
            m.ox = q.BGXRefInternal[i - 2] - row * m.b;
            m.oy = q.BGYRefInternal[i - 2] - row * m.d;
            if (q.BGCnt[i] & 0x2000) {
                // All bitmap dimensions divide the corresponding tile extent.
                const s32 range = (128 << (q.BGCnt[i] >> 14)) * 256;
                m.ox &= range - 1;
                m.oy &= range - 1;
            }
        }
        const unsigned shown = layer & 15 & ~u32(bg3);
        if (captures.held && shown)
            Pictures(e, next, shown);
        if ((layer & 16) && s.gpuObj)
            next.picture[4] = s.pictures.bank + 1;
        if (s.to != y || !EqualWords(s.reg, next))
            Flush(e);
        // Changes wait until a layer shows tiles or extended palettes.
        s.tiled = shown || (d & 0xc0000000);
        if (s.tiled && (!s.known || (gpu.PendingLayers & (1u << e)))) {
            if (e)
                Separate(gpu.VRAMMap_BBG, 8);
            else
                Separate(gpu.VRAMMap_ABG, 32);
            gpu.PendingLayers &= ~(1u << e);
            if (!e) {
                auto bg = gpu.VRAMDirty_ABGExtPal.DeriveState(gpu.VRAMMap_ABGExtPal, gpu);
                auto obj = gpu.VRAMDirty_AOBJExtPal.DeriveState(&gpu.VRAMMap_AOBJExtPal, gpu);
                gpu.MakeVRAMFlat_ABGExtPalCoherent(bg);
                gpu.MakeVRAMFlat_AOBJExtPalCoherent(obj);
                Colors(s, bg, obj);
                auto dirty = gpu.VRAMDirty_ABG.DeriveState(gpu.VRAMMap_ABG, gpu);
                Tiles(e, dirty, [&] { gpu.MakeVRAMFlat_ABGCoherent(dirty); });
            } else {
                auto bg = gpu.VRAMDirty_BBGExtPal.DeriveState(gpu.VRAMMap_BBGExtPal, gpu);
                auto obj = gpu.VRAMDirty_BOBJExtPal.DeriveState(&gpu.VRAMMap_BOBJExtPal, gpu);
                gpu.MakeVRAMFlat_BBGExtPalCoherent(bg);
                gpu.MakeVRAMFlat_BOBJExtPalCoherent(obj);
                Colors(s, bg, obj);
                auto dirty = gpu.VRAMDirty_BBG.DeriveState(gpu.VRAMMap_BBG, gpu);
                Tiles(e, dirty, [&] { gpu.MakeVRAMFlat_BBGCoherent(dirty); });
            }
            s.known = true;
        }
        const u32 mask = e ? 0xcc : 0x33;
        const u16 *pal = reinterpret_cast<const u16 *>(gpu.Palette + e * 1024);
        if (!s.fresh || ((gpu.PaletteDirty & mask) && !EqualPixels(pal, s.palette, 256))) {
            Flush(e);
            s.reusable = false;
            profile::sample.auxBytes += 2048;
            memcpy(s.palette, pal, sizeof(s.palette));
            for (unsigned i = 0; i < 512; ++i) {
                const u32 c = pal[i];
                s.colors[i] = ((c & 31) << 1) | ((c & 992) << 4) | ((c & 31744) << 7) |
                              ((c & 32768) >> 7) | 0xff000000;
            }
            glBindTexture(GL_TEXTURE_2D, s.textures[1]);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 2, GL_RGBA, GL_UNSIGNED_BYTE, s.colors);
        }
        gpu.PaletteDirty &= ~mask;
        if (full)
            UploadColors(e);
        if ((layer & 16) && !s.gpuObj)
            memcpy(s.obj[y], obj, 1024);
        // The shader applies OBJ windows that are drawn on the GPU.
        if (d & 0xe000)
            Windows(e, y, (d & 0x8000) && !s.gpuObj ? window : nullptr);
        if (s.from == s.to) {
            s.from = y;
            s.reg = next;
        }
        s.to = y + 1;
        s.rendered[y] = 1;
        s.used = s.fresh = true;
        return true;
    }
};
std::unique_ptr<Mixer> mix;
} // namespace

// Logs which bytes the GPU does not store as they are, with and without the
// margin of the shaders.
void MeasureObjects() {
    // The objects of a menu that turns its icons: 25 of 64x64 pixels
    auto batch = std::make_unique<SpriteBatch>();
    objects::Pictures images;
    if (!batch->Init() || !images.Init(256))
        return;
    std::unique_ptr<u8[]> noise(new u8[256 * 512]);
    for (u32 i = 0, seed = 1; i < 256 * 512; ++i)
        noise[i] = (seed = seed * 1664525 + 1013904223) >> 24;
    for (unsigned row = 0; row < 256; ++row)
        images.Update(row, noise.get());
    images.Changed();
    GLuint image, fbo;
    glGenTextures(1, &image);
    glGenFramebuffers(1, &fbo);
    InitTexture(image, 256, 192);
    gpu_stats::Bind(fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, image, 0);
    const u32 map[16]{};
    u32 times[2];
    for (unsigned bitmap = 0; bitmap < 2; ++bitmap) {
        u16 oam[512]{};
        for (unsigned i = 0; i < 128; ++i)
            oam[4 * i] = 0x200;
        for (unsigned i = 0; i < 25; ++i) {
            oam[4 * i] = 0x100 | bitmap * 0xc00 | i / 5 * 30;
            oam[4 * i + 1] = 0xc000 | i % 5 * 45;
            oam[4 * i + 2] = bitmap * 0xf000 | i * 8;
        }
        const int turn[] = {226, 226, -227, 226};
        for (unsigned i = 0; i < 4; ++i)
            oam[4 * i + 3] = turn[i];
        batch->Build(oam, 0x50, false, map, 8, 0, images, images.Clock());
        batch->Draw(fbo, images, 256, 0, batch->visible);
        glFinish();
        const u32 t = profile::Clock();
        for (int i = 0; i < 8; ++i)
            batch->Draw(fbo, images, 256, 0, batch->visible);
        glFinish();
        times[bitmap] = profile::Clock() - t;
    }
    guard::Log("GL us: 8 passes with 25 objects %u, as bitmaps %u, error %x", times[0], times[1], glGetError());
    // The driver compiles a program for each blend state. 24 small draws that
    // go through 1 to 8 states show how many results it keeps.
    char text[100]{};
    int length = 0;
    layers::Program program;
    if (program.Init(layers::Flat, false)) {
        static constexpr GLenum sources[] = {GL_ONE, GL_ZERO, GL_SRC_ALPHA, GL_DST_ALPHA};
        static constexpr float corner[] = {-1, -1, -.9f, -1, -1, -.9f};
        gpu_stats::Bind(fbo);
        program.Use({});
        glEnable(GL_BLEND);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, corner);
        for (unsigned states = 1; states <= 8; ++states) {
            u32 t = 0;
            for (unsigned i = 0; i < 24 + states; ++i) {
                if (i == states) {
                    glFinish();
                    t = profile::Clock();
                }
                glBlendFunc(sources[i % states % 4], i % states < 4 ? GL_ONE : GL_ONE_MINUS_SRC_ALPHA);
                glDrawArrays(GL_TRIANGLES, 0, 3);
            }
            glFinish();
            length += snprintf(text + length, sizeof(text) - length, " %u", unsigned(profile::Clock() - t));
        }
        glDisable(GL_BLEND);
    }
    guard::Log("GL us: 24 draws with 1 to 8 blend states%s", text);
    gpu_stats::Bind(0);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &image);
}
void CheckBytes() {
    static constexpr char source[] = "precision highp float;uniform float margin;void main(){"
                                     "gl_FragColor=vec4(floor(gl_FragCoord.x))/255.+margin;}";
    const GLuint program = guard::Link("bytes", vs, source, {"pos"});
    if (!program)
        return;
    GLuint image, fbo;
    glGenTextures(1, &image);
    glGenFramebuffers(1, &fbo);
    InitTexture(image, 256, 192);
    gpu_stats::Bind(fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, image, 0);
    glViewport(0, 0, 256, 192);
    glDisable(GL_DITHER);
    glUseProgram(program);
    static constexpr float rect[] = {-1, -1, 1, -1, -1, 1, 1, 1};
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, rect);
    for (int k = 0; k < 4; ++k) {
        static constexpr int margins[] = {0, 10, 5, 20}; // in 1/10000
        glUniform1f(glGetUniformLocation(program, "margin"), margins[k] / 10000.f);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        u8 found[1024]{};
        glReadPixels(0, 0, 256, 1, GL_RGBA, GL_UNSIGNED_BYTE, found);
        char text[200]{};
        int length = 0, wrong = 0;
        for (int i = 0; i < 256; ++i)
            if (const int v = found[4 * i + 1]; v != i && ++wrong && length < 160)
                length += snprintf(text + length, sizeof(text) - length, " %d>%d", i, v);
        guard::Log("bytes margin=%d wrong=%d%s", margins[k], wrong, text);
    }
    gpu_stats::Bind(0);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &image);
    glDeleteProgram(program);
}

bool Start(GPU &gpu) {
    mix.reset(new (std::nothrow) Mixer(gpu));
    if (mix && mix->Init())
        return true;
    Stop();
    return false;
}
void Stop() {
    gpu_stats::Bind(0);
    mix.reset();
}
void Prove() {
    for (unsigned i = 0; i < layers::Kinds; ++i)
        for (unsigned full = 0; full < 2; ++full)
            layers::Program().Init(i, full);
    std::make_unique<SpriteBatch>()->Init();
    std::make_unique<Trail>()->Init();
    std::make_unique<Captures>()->Init();
    gpu_stats::Bind(0);
    glGetError();
}
void Begin() {
    if (!mix)
        return;
    if (mix->swap != mix->gpu.ScreenSwap)
        for (auto &s : mix->side)
            s.reusable = false;
    mix->swap = mix->gpu.ScreenSwap;
    for (auto &s : mix->side) {
        s.used = s.complete = s.steady = false;
        s.from = s.to = 0;
        memset(s.rendered, 0, sizeof(s.rendered));
    }
}
void PrepareSprites(unsigned e) {
    if (mix && mix->captures.held)
        mix->PrepareSprites(e);
}
bool Sprites(unsigned e, bool changed, const u32 *rows) {
    return mix && mix->Sprites(e, changed, rows);
}
const u16 *SpriteState(unsigned e, unsigned &disp) {
    if (!mix || !mix->side[e].gpuObj)
        return nullptr;
    disp = mix->side[e].disp;
    return mix->side[e].oam;
}
bool Line(unsigned engine, unsigned line, const u32 *sprites, const u8 *window) {
    return mix && mix->Line(engine, line, sprites, window);
}
bool SkipLine(unsigned y) { return SkipLines(y, 0); }
bool SkipLines(unsigned y, unsigned count) {
    if (!mix)
        return false;
    Strip &a = mix->side[0], &b = mix->side[1];
    GPU &gpu = mix->gpu;
    if (!a.steady || !b.steady || a.to != y || b.to != y || a.from == y || b.from == y ||
        gpu.PaletteDirty)
        return false;
    // Changes for layers that are off wait until they are shown.
    const u32 objects = (a.reg.enable >> 4 & 1) | (b.reg.enable >> 3 & 2);
    if ((gpu.PendingLayers & (u32(a.tiled) | u32(b.tiled) << 1 | objects << 2)) || (gpu.OAMDirty & objects))
        return false;
    const u32 end = y + std::max(count, 1u);
    for (u32 n = 0; n < 2; ++n) {
        Strip &s = mix->side[n];
        GPU2D &engine = n ? gpu.GPU2D_B : gpu.GPU2D_A;
        if (s.reg.disp & 0xe000)
            for (u32 line = y; line < end; ++line) {
                mix->Windows(n, line, nullptr);
                if (count)
                    engine.UpdateWindows(line + 1);
            }
        else if (count)
            engine.UpdateWindows(y + 1, end);
        s.to = end;
        memset(&s.rendered[y], 1, end - y);
    }
    return true;
}
void Finish() {
    if (mix) {
        mix->Flush(0);
        mix->Flush(1);
        if (mix->trail.pending && mix->side[0].to == 192)
            mix->trail.Finish(mix->side[0].textures[4]);
        mix->FinishCapture();
    }
}
bool Capturing() {
    return mix && (mix->trail.active || mix->captures.bank >= 0);
}
bool Held(unsigned bank) {
    return mix && mix->captures.held >> bank & 1;
}
void DropHeld(const u32 *map, u64 *rows, unsigned pages) {
    if (mix)
        mix->DropHeld(map, rows, pages);
}
void ReleaseCapture(unsigned bank) {
    if (Held(bank))
        mix->captures.Store(mix->gpu, bank);
    if (!mix || mix->trail.bank != int(bank))
        return;
    if (mix->trail.pending) { // while the frame is being drawn
        mix->Flush(0);
        mix->trail.Abort(mix->gpu, mix->side[0].fbo, mix->side[0].to);
    } else
        mix->trail.Store(mix->gpu);
}
unsigned Screen(unsigned screen, const void *cpu) {
    if (!mix)
        return 0;
    auto &s = mix->side[screen ^ unsigned(!mix->swap)];
    if (!s.used)
        return 0;
    mix->Flush(screen ^ unsigned(!mix->swap));
    auto &trail = mix->trail;
    if (&s == &mix->side[0] && trail.active) {
        trail.Finish(s.textures[4]);
        return trail.textures[trail.shown];
    }
    if (&s == &mix->side[0] && mix->captures.tinted)
        return trail.textures[2];
    // Only the lines that needed software are uploaded, even when a
    // register changes the display mode halfway through a frame.
    if (!s.complete) {
        glBindTexture(GL_TEXTURE_2D, s.textures[4]);
        for (unsigned y = 0; y < 192;) {
            if (s.rendered[y]) {
                ++y;
                continue;
            }
            unsigned start = y++;
            while (y < 192 && !s.rendered[y])
                ++y;
            s.reusable = false;
            profile::sample.auxBytes += 1024 * (y - start);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, start, 256, y - start, GL_RGBA, GL_UNSIGNED_BYTE,
                            static_cast<const u32 *>(cpu) + start * 256);
        }
        s.complete = true;
    }
    return s.textures[4];
}
void Download(void *top, void *bottom) {
    for (unsigned i = 0; i < 2; i++) {
        void *dst = i ? bottom : top;
        if (!Screen(i, dst))
            continue;
        auto &s = mix->side[i ^ unsigned(!mix->swap)];
        const auto &trail = mix->trail;
        const bool a = &s == &mix->side[0];
        gpu_stats::Bind(a && trail.active ? trail.fbo[trail.shown] : a && mix->captures.tinted ? trail.fbo[2] : s.fbo);
        glReadPixels(0, 0, 256, 192, GL_RGBA, GL_UNSIGNED_BYTE, dst);
        gpu_stats::Bind(0);
    }
}
} // namespace belle::compose
