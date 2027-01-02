// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include "GPU3D.h"
#include "atlas.h"
#include "guard.h"
#include "meshes.h"
#include "gpu_stats.h"
#include "../app/profile.h"
#include "../cpu/cache_lines.h"
#include <GLES2/gl2.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>

// Draws the polygon list of a frame with hardware triangles. Everything that
// needs more than one texture or the finished depth is a pass of its own,
// since the phone only compiles short shaders and has no stencil buffer.
// A draw costs the CPU of the phone up to 150 us with the changes of state in
// front of it. So the vertices carry what differs between polygons, and a
// frame only takes a few draws.
namespace belle::raster {
using namespace melonDS;

// GL's bottom row corresponds to line zero of the DS. One vertex shader for
// all programs, so that a second pass hits the same depth. The DS samples at
// the corner of a pixel and GL in the middle, so shift by almost a half. The
// remainder keeps samples off the exact borders of texels. The GPU cuts vertices
// off to 1/16 of a pixel towards the middle of the screen, which makes .4 to
// .4375 on the left and .375 on the right. From .4375 on it would be one half
// on the left, and tiles show seams there.
constexpr char sceneVS[] = R"(
attribute vec4 spot, color, place, info;
attribute vec2 depth, wrap;
varying highp vec2 uv;
varying mediump vec4 v, kind;
varying highp vec4 tile, period;
void main(){
    gl_Position=vec4((spot.xy+.4)*vec2(1./128.,1./96.)-1.,depth.x*2.-1.,1.)*depth.y;
    uv=spot.zw*.0625;
    v=color;
    kind=info;
    tile=place*8.;
    // A coordinate that is clamped never turns over.
    vec2 size=tile.zw*max(wrap,vec2(1.));
    period=vec4(size,min(wrap,vec2(1.))/size);
})";
// Reads a texel of the atlas. tile: origin and size of the texture, period:
// after how many texels it repeats, twice the size if it is mirrored, and the
// inverse, which is zero without repetition. Interpolation may leave all of
// them slightly off, so round them.
constexpr char texelFS[] = R"(
precision highp float;
varying highp vec2 uv;
varying mediump vec4 v, kind;
varying highp vec4 tile, period;
uniform sampler2D tex;
uniform vec2 scale;
vec4 texel(){
    vec2 t=floor(uv), n=floor(period.xy+.5), size=floor(tile.zw+.5);
    t-=n*floor((t+.25)*period.zw);
    t=clamp(t,vec2(0.),n-1.);
    t=min(t,size*2.-1.-t);
    return floor(texture2D(tex,(floor(tile.xy+.5)+t+.5)*scale)*255.+.5);
}
)";
// The cache decodes every DS texture format to RGB666/A5. Do the integer DS
// modulation here. Alpha is associated by the blend unit. kind: polygon ID,
// fog, greatest alpha that is not drawn, decal mode
constexpr char sceneFS[] = R"(
#ifdef TOON
uniform sampler2D ramps;
uniform float highlight;
#endif
void main(){
    vec4 t=texel(), c=floor(v+.04);
#ifdef TOON
    vec3 light=floor(texture2D(ramps,vec2((floor(c.r*.5)+.5)*.015625,.25)).rgb*255.+.5);
    c.rgb=highlight>.5?c.rrr:light;
#endif
    vec4 p=floor(((c+1.)*(t+1.)-1.)*vec4(.015625,.015625,.015625,.03125));
    if(kind.w>.5) p=vec4(floor((t.rgb*t.a+c.rgb*(31.-t.a))/31.+.02),c.a);
    if(p.a<=kind.z+.02) discard;
#ifdef TOON
    if(highlight>.5) p.rgb=min(p.rgb+light,63.);
#endif
    gl_FragColor=p*vec4(1./63.,1./63.,1./63.,1./31.);
})";
// Z of the visible polygon, its ID and whether it takes fog
constexpr char attrFS[] = R"(
uniform float near;
void main(){
    if(texel().a<=kind.z+.02) discard;
    float z=floor((near>0.?near/max(1.-gl_FragCoord.z,.00000006):gl_FragCoord.z*16777215.)+.5);
    z=min(z,16777215.);
    float hi=floor(z*.0000152587890625), rest=z-hi*65536., mid=floor(rest*.00390625);
    gl_FragColor=vec4(hi,mid,rest-mid*256.,floor(kind.x+.5)+128.*floor(kind.y+.5))/255.+.0005;
})";
constexpr char volumeFS[] = "precision mediump float;void main(){gl_FragColor=vec4(1.);}";
// Shadows cover the pixels behind their volume, but not the object that
// casts them.
constexpr char shadowFS[] = R"(
precision highp float;
varying mediump vec4 v, kind;
uniform sampler2D volumes, attrs;
float rem(float x,float n,float r){return x-n*floor(x*r);}
void main(){
    vec2 at=gl_FragCoord.xy/vec2(256.,192.);
    if(texture2D(volumes,at).r<.5) discard;
    if(rem(floor(texture2D(attrs,at).a*255.+.5),128.,.0078125)==floor(kind.x+.5)) discard;
    gl_FragColor=v*vec4(1./63.,1./63.,1./63.,1./31.);
})";
constexpr char quadVS[] = "attribute vec2 pos;void main(){gl_Position=vec4(pos,0.,1.);}";
// A different polygon ID with a greater Z in any of the four neighbors. The
// margin keeps coplanar polygons from outlining their seams.
constexpr char edgeFS[] = R"(
precision highp float;
uniform sampler2D attrs, ramps;
uniform vec4 clear;
uniform float amount;
float z, id;
float rem(float x,float n,float r){return x-n*floor(x*r);}
float behind(vec2 at){
    vec4 n=floor(texture2D(attrs,at/vec2(256.,192.))*255.+.5);
    if(at.x<0.||at.y<0.||at.x>256.||at.y>192.) n=clear;
    return rem(n.a,128.,.0078125)!=id&&z+512.<dot(n.rgb,vec3(65536.,256.,1.))?1.:0.;
}
void main(){
    vec4 a=floor(texture2D(attrs,gl_FragCoord.xy/vec2(256.,192.))*255.+.5);
    z=dot(a.rgb,vec3(65536.,256.,1.));
    id=rem(a.a,128.,.0078125);
    float e=behind(gl_FragCoord.xy-vec2(1.,0.))+behind(gl_FragCoord.xy+vec2(1.,0.))+
            behind(gl_FragCoord.xy-vec2(0.,1.))+behind(gl_FragCoord.xy+vec2(0.,1.));
    if(e<.5) discard;
    gl_FragColor=vec4(texture2D(ramps,vec2((32.+floor(id*.125)+.5)*.015625,.25)).rgb*(255./63.),amount);
})";
constexpr char fogFS[] = R"(
precision highp float;
uniform sampler2D attrs, ramps;
uniform vec3 color;
uniform vec2 range;
float density(float i){return floor(texture2D(ramps,vec2((i+.5)*.015625,.75)).r*255.+.5);}
void main(){
    vec4 a=floor(texture2D(attrs,gl_FragCoord.xy/vec2(256.,192.))*255.+.5);
    if(a.a<128.) discard;
    float z=dot(a.rgb,vec3(65536.,256.,1.));
    float t=clamp(floor((z-range.x)*.25)*range.y,0.,32.), i=floor(t);
    float d=floor(mix(density(i),density(i+1.),t-i));
    gl_FragColor=vec4(color,d>126.5?1.:d*.0078125);
})";

struct Scene {
    struct Point {
        s16 x, y, s, t;
        float z, w;
        // Bytes. place: origin and size in units of 8 texels, wrap: 0 clamps,
        // 1 repeats, 2 repeats mirrored
        u32 color, place, info, wrap;
    };
    static_assert(sizeof(Point) == 32);
    // The place of a DS texture in the atlas
    struct Tile {
        u32 param, palette, place, wrap, page, frame;
    };
    struct Batch {
        u32 page, mode, first, count;
    };
    // Bits of a mode. The others are those of the polygon attributes: 0x800
    // writes the depth, 0x4000 draws at equal depth.
    static constexpr u32 Blended = 1, Toon = 2, Volume = 4, Shadow = 8;
    static constexpr u32 MaxPolygons = 2048, MaxPoints = 45056, MaxIndices = 3 * 45056;
    struct Program {
        GLuint name = 0;
        GLint highlight = -1, near = -1, scale = -1, clear = -1, amount = -1, color = -1, range = -1;
        GLint rows = -1;
        u32 page = ~0u; // that the scale belongs to
        ~Program() {
            if (name)
                glDeleteProgram(name);
        }
        bool Init(const char *title, const char *vs, const std::string &fs, bool quad = false) {
            name = vs == meshVS ? guard::Link(title, vs, fs.c_str(), {"spot", "color", "place", "info", "shape", "st", "wrap"},
                                              guard::Associated)
                   : quad ? guard::Link(title, vs, fs.c_str(), {"pos"}, guard::Associated)
                        : guard::Link(title, vs, fs.c_str(), {"spot", "depth", "color", "place", "info", "wrap"},
                                      guard::Associated);
            if (!name)
                return false;
            glUseProgram(name);
            constexpr const char *samplers[] = {"tex", "ramps", "volumes", "attrs"};
            for (int i = 0; i < 4; ++i)
                if (const GLint at = glGetUniformLocation(name, samplers[i]); at >= 0)
                    glUniform1i(at, i);
            // Asking takes a round trip to the GPU, so only do it once.
            highlight = glGetUniformLocation(name, "highlight");
            near = glGetUniformLocation(name, "near");
            scale = glGetUniformLocation(name, "scale");
            clear = glGetUniformLocation(name, "clear");
            amount = glGetUniformLocation(name, "amount");
            color = glGetUniformLocation(name, "color");
            range = glGetUniformLocation(name, "range");
            rows = glGetUniformLocation(name, "m");
            return true;
        }
    } plain, toon, attr, volume, shadow, edge, fog, meshPlain, meshToon, meshAttr;
    Meshes meshes;
    Atlas &atlas;
    GLuint ramps = 0, attrs = 0, volumes = 0, attrFbo = 0, volumeFbo = 0, corners = 0;
    // Vertices and indices. The frames before may still be in use by the GPU.
    GLuint buffers[3][2]{};
    unsigned turn = 0;
    u32 rampData[2][64]{};
    std::unique_ptr<Point[]> points;
    // Solid polygons in their order, then all as they are drawn. "into" gets
    // the next ones.
    std::unique_ptr<u16[]> loose, indices;
    u16 *into = nullptr;
    Batch batches[MaxPolygons], runs[MaxPolygons];
    Tile tiles[256]{};
    // By the place in the order: a translucent polygon that must not cover the
    // others of its group twice, counted from one
    u8 once[MaxPolygons]{};
    u32 pointCount = 0, looseCount = 0, indexCount = 0, stamp = 0;
    // The polygons of a strip share vertices. One more than the point of each
    // vertex of the DS. Those from "fresh" on have the state in "look".
    u16 placed[6144]{};
    u32 look[5]{}, fresh = 0;
    float near = 0; // for the W buffer, else zero

    explicit Scene(Atlas &a) : atlas(a) {}
    ~Scene() {
        glDeleteBuffers(6, buffers[0]);
        glDeleteBuffers(1, &corners);
        glDeleteTextures(1, &ramps);
        glDeleteTextures(1, &attrs);
        glDeleteTextures(1, &volumes);
        glDeleteFramebuffers(1, &attrFbo);
        glDeleteFramebuffers(1, &volumeFbo);
    }
    bool Programs() {
        const std::string texel = texelFS;
        // Not &&, so that a trial covers all of them
        return plain.Init("scene", sceneVS, texel + sceneFS) &
               toon.Init("scene-toon", sceneVS, "#define TOON\n" + texel + sceneFS) &
               attr.Init("scene-attributes", sceneVS, texel + attrFS) & volume.Init("scene-volume", sceneVS, volumeFS) &
               shadow.Init("scene-shadow", sceneVS, shadowFS) & edge.Init("scene-edge", quadVS, edgeFS, true) &
               fog.Init("scene-fog", quadVS, fogFS, true) & meshPlain.Init("mesh", meshVS, texel + sceneFS) &
               meshToon.Init("mesh-toon", meshVS, "#define TOON\n" + texel + sceneFS) &
               meshAttr.Init("mesh-attributes", meshVS, texel + attrFS);
    }
    bool Init(GLuint depth) {
        if (!Programs())
            return false;
        points.reset(new (std::nothrow) Point[MaxPoints]);
        // With room for the rest of a line of the cache
        loose.reset(new (std::nothrow) u16[MaxIndices + 16]);
        indices.reset(new (std::nothrow) u16[2 * MaxIndices + 16]);
        if (!points || !loose || !indices)
            return false;
        auto image = [](GLuint &id, int w, int h, const void *data) {
            glGenTextures(1, &id);
            glBindTexture(GL_TEXTURE_2D, id);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, data);
        };
        auto target = [&](GLuint &id, GLuint &fbo) {
            image(id, 256, 192, nullptr);
            glGenFramebuffers(1, &fbo);
            gpu_stats::Bind(fbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, id, 0);
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth);
            return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        };
        image(ramps, 64, 2, rampData);
        glGenBuffers(6, buffers[0]);
        meshes.Init();
        static constexpr float quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
        glGenBuffers(1, &corners);
        glBindBuffer(GL_ARRAY_BUFFER, corners);
        glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        const bool ok = target(attrs, attrFbo) && target(volumes, volumeFbo);
        gpu_stats::Bind(0);
        return ok;
    }
    static u32 Expand(u32 c) {
        const auto channel = [&](u32 shift) {
            const u32 v = c >> shift & 31;
            return v ? v * 2 + 1 : 0;
        };
        return channel(0) | channel(5) << 8 | channel(10) << 16;
    }
    // Toon colors, then outline colors, and fog densities in the second row
    void UploadRamps(const GPU3D &g) {
        u32 data[2][64]{};
        for (unsigned i = 0; i < 32; ++i)
            data[0][i] = Expand(g.RenderToonTable[i]);
        for (unsigned i = 0; i < 8; ++i)
            data[0][32 + i] = Expand(g.RenderEdgeTable[i]);
        for (unsigned i = 0; i < 34; ++i)
            data[1][i] = g.RenderFogDensityTable[i];
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, ramps);
        if (memcmp(data, rampData, sizeof(data))) {
            memcpy(rampData, data, sizeof(data));
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 64, 2, GL_RGBA, GL_UNSIGNED_BYTE, data);
        }
        glActiveTexture(GL_TEXTURE0);
    }
    float Depth(s32 z) const { return near > 0 ? std::max(0.f, 1 - near / std::max(1, z)) : z * (1 / 16777215.f); }

    // Finds a texture, or the white corner of a page without one.
    const Tile &Lookup(auto &cache, u32 param, u32 palette) {
        u32 at = (param ^ palette * 0x9e37) * 0x9e3779b1u >> 24;
        for (unsigned n = 0; n < 8 && tiles[at].frame == stamp; ++n, at = (at + 1) & 255)
            if (tiles[at].param == param && tiles[at].palette == palette)
                return tiles[at];
        Tile &t = tiles[at];
        t = {param, palette, 1 << 16 | 1 << 24, 0, 0, stamp};
        if (param) {
            u32 slot, layer, *variant;
            cache.GetTexture(param, palette, slot, layer, variant);
            const auto &s = atlas.slots[slot];
            const auto wrap = [&](u32 bits) { return !(bits & 1) ? 0 : bits & 4 ? 2 : 1; };
            t.page = s.page;
            t.place = s.x / 8 | s.y / 8 << 8 | s.w / 8 << 16 | s.h / 8 << 24;
            t.wrap = wrap(param >> 16) | wrap(param >> 17) << 8;
        }
        return t;
    }
    void Line(Point a, Point b) {
        if (pointCount + 4 > MaxPoints || looseCount + 6 > MaxIndices)
            return;
        const int dx = b.x - a.x, dy = b.y - a.y;
        const bool flat = std::abs(dx) >= std::abs(dy);
        // One pixel wide, with the last pixel
        if (flat)
            (dx < 0 ? a : b).x += 1;
        else
            (dy < 0 ? a : b).y += 1;
        Point c = b, d = a;
        (flat ? c.y : c.x) += 1;
        (flat ? d.y : d.x) += 1;
        const u32 at = pointCount;
        points[pointCount++] = a;
        points[pointCount++] = b;
        points[pointCount++] = c;
        points[pointCount++] = d;
        for (u32 i : {0, 1, 2, 0, 2, 3})
            into[looseCount++] = at + i;
    }
    struct Box {
        int left, right, top, bottom;
        s32 nearest, farthest;
        bool Meets(const Box &b) const {
            return left < b.right && b.left < right && top < b.bottom && b.top < bottom;
        }
        void Add(const Box &b) {
            left = std::min(left, b.left), right = std::max(right, b.right);
            top = std::min(top, b.top), bottom = std::max(bottom, b.bottom);
            nearest = std::min(nearest, b.nearest), farthest = std::max(farthest, b.farthest);
        }
    };
    Box Bounds(const GeoVertex *vertices, const GeoPolygon &p) const {
        Box b{32767, -32768, 32767, -32768, 0x7fffffff, 0};
        for (u32 i = 0; i < p.NumVertices; ++i) {
            const GeoVertex &v = vertices[p.Base + p.Offset[i]];
            const s32 z = near > 0 ? v.W : v.Z;
            b.Add({v.X, v.X, v.Y, v.Y, z, z});
        }
        return b;
    }
    // Whether an edge of p has all of q on its other side
    static bool Apart(const GeoVertex *vertices, const GeoPolygon &p, const GeoPolygon &q) {
        const auto at = [&](const GeoPolygon &of, u32 i) -> const GeoVertex & { return vertices[of.Base + of.Offset[i]]; };
        for (u32 i = 0; i < p.NumVertices; ++i) {
            const GeoVertex &a = at(p, i), &b = at(p, i + 1 < p.NumVertices ? i + 1 : 0);
            const int dx = b.X - a.X, dy = b.Y - a.Y;
            if (!dx && !dy)
                continue;
            const auto range = [&](const GeoPolygon &of, int &low, int &high) {
                low = 0x7fffffff, high = -low;
                for (u32 k = 0; k < of.NumVertices; ++k) {
                    const GeoVertex &v = at(of, k);
                    const int side = dx * (v.Y - a.Y) - dy * (v.X - a.X);
                    low = std::min(low, side), high = std::max(high, side);
                }
            };
            int low, high, from, to;
            range(p, low, high);
            range(q, from, to);
            if (high <= from || to <= low)
                return true;
        }
        return false;
    }
    // The DS does not blend a translucent polygon over another one with the
    // same ID. Without a stencil buffer the depth has to keep them apart, which
    // works as long as nothing behind the group follows.
    void Group(const GPU3D &g, u32 opaque, u32 count) {
        const auto blended = [&](u32 i) -> const GeoPolygon * {
            const auto &p = g.RenderPolygons[g.RenderOrder[i]];
            return !(p.Flags & (GeoPolygon::Degenerate | GeoPolygon::Shadow | GeoPolygon::ShadowMask)) &&
                           (p.Flags & GeoPolygon::Translucent) && (p.Attr & 0x1f0000)
                       ? &p
                       : nullptr;
        };
        constexpr u32 Neighbors = 4, Groups = 8;
        memset(once, 0, count);
        for (u32 i = opaque, groups = 0; i < count && groups < Groups;) {
            const GeoPolygon *first = blended(i);
            const auto joins = [&](u32 at) {
                const GeoPolygon *p = at < count ? blended(at) : nullptr;
                return p && !((p->Attr ^ first->Attr) & 0x3f000000) && !(p->Attr & 0x4800);
            };
            if (!first || (first->Attr & 0x4800) || !joins(i + 1)) {
                ++i;
                continue;
            }
            Box last[Neighbors], all = last[0] = Bounds(g.RenderVertices, *first);
            bool meet = false;
            u32 end = i + 1;
            for (; joins(end); ++end) {
                const Box b = Bounds(g.RenderVertices, *blended(end));
                for (u32 k = 1; k <= std::min(Neighbors, end - i) && !meet; ++k)
                    meet = b.Meets(last[(end - i - k) % Neighbors]) &&
                           !Apart(g.RenderVertices, *blended(end), *blended(end - k)) &&
                           !Apart(g.RenderVertices, *blended(end - k), *blended(end));
                last[(end - i) % Neighbors] = b;
                all.Add(b);
            }
            if (meet) {
                ++groups;
                for (u32 k = end; k < count && meet; ++k)
                    if (const GeoPolygon *p = blended(k)) {
                        const Box b = Bounds(g.RenderVertices, *p);
                        meet = !b.Meets(all) || b.farthest < all.nearest;
                    }
                if (meet)
                    for (u32 k = i; k < end; ++k)
                        once[k] = std::min<u32>(k - i + 1, 255);
            }
            i = end;
        }
    }
    void Emit(const GeoVertex *vertices, const GeoPolygon &p, const Tile &tile, u32 ref, float behind = 0) {
        const u32 n = p.NumVertices, alpha = p.Attr >> 16 & 31;
        if (pointCount + n > MaxPoints || looseCount + 3 * n > MaxIndices)
            return;
        const u32 opacity = (alpha ? alpha : 31) << 24, place = tile.place, wrap = tile.wrap,
                  info = (p.Attr >> 24 & 63) | (p.Attr >> 15 & 1) << 8 | ref << 16 | u32((p.Attr & 0x30) == 0x10) << 24;
        const bool lines = !alpha || p.Type || n < 3;
        Point own[10], *out = lines ? own : &points[pointCount];
        u32 back;
        memcpy(&back, &behind, 4);
        if (look[0] != place || look[1] != info || look[2] != wrap || look[3] != opacity || look[4] != back) {
            look[0] = place, look[1] = info, look[2] = wrap, look[3] = opacity, look[4] = back;
            fresh = pointCount;
        }
        u32 at[10];
        for (u32 j = 0; j < n; ++j) {
            const u32 from = p.Base + p.Offset[j];
            if (!lines) {
                if (placed[from] > fresh) {
                    at[j] = placed[from] - 1;
                    continue;
                }
                at[j] = out - points.get();
                placed[from] = at[j] + 1;
            }
            const GeoVertex &v = vertices[from];
            u32 color;
            memcpy(&color, v.Color, 4);
            memcpy(&out->x, &v.X, 4);
            memcpy(&out->s, &v.S, 4);
            out->z = (near > 0 ? Depth(v.W) : v.Z * (1 / 16777215.f)) + behind;
            out->w = std::max(1, v.W);
            out->color = (color & 0xffffff) | opacity;
            out->place = place;
            out->info = info;
            out->wrap = wrap;
            ++out;
        }
        if (!lines) {
            u16 *to = &into[looseCount];
            OpenLines(to, to + 3 * (n - 2));
            for (u32 j = 2; j < n; ++j) {
                *to++ = at[0];
                *to++ = at[j - 1];
                *to++ = at[j];
            }
            looseCount += 3 * (n - 2);
            pointCount = out - points.get();
        } else if (alpha || n < 3) {
            // All corners on one line. Draw it once, it may be translucent.
            auto before = [](const Point &a, const Point &b) { return a.y < b.y || (a.y == b.y && a.x < b.x); };
            const auto ends = std::minmax_element(own, own + n, before);
            Line(*ends.first, *ends.second);
        } else
            for (u32 j = 0; j < n; ++j)
                Line(own[j ? j - 1 : n - 1], own[j]);
    }
    void Pointers() {
        for (int i = 0; i < 6; ++i)
            glEnableVertexAttribArray(i);
        glBindBuffer(GL_ARRAY_BUFFER, buffers[turn][0]);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buffers[turn][1]);
        const auto at = [](std::size_t offset) { return reinterpret_cast<const void *>(offset); };
        glVertexAttribPointer(0, 4, GL_SHORT, GL_FALSE, sizeof(Point), at(offsetof(Point, x)));
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(Point), at(offsetof(Point, z)));
        glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_FALSE, sizeof(Point), at(offsetof(Point, color)));
        glVertexAttribPointer(3, 4, GL_UNSIGNED_BYTE, GL_FALSE, sizeof(Point), at(offsetof(Point, place)));
        glVertexAttribPointer(4, 4, GL_UNSIGNED_BYTE, GL_FALSE, sizeof(Point), at(offsetof(Point, info)));
        glVertexAttribPointer(5, 2, GL_UNSIGNED_BYTE, GL_FALSE, sizeof(Point), at(offsetof(Point, wrap)));
    }
    // With the arrays in the memory of the application, the driver of the phone
    // copies all vertices up to the last one for every draw.
    void Upload() {
        profile::Timer timer(profile::sample.vertexUpload);
        turn = (turn + 1) % 3;
        glBindBuffer(GL_ARRAY_BUFFER, buffers[turn][0]);
        glBufferData(GL_ARRAY_BUFFER, pointCount * sizeof(Point), points.get(), GL_STREAM_DRAW);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buffers[turn][1]);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, indexCount * sizeof(u16), indices.get(), GL_STREAM_DRAW);
        profile::sample.vertices += pointCount;
    }
    static void NoPointers() {
        for (int i = 1; i < 7; ++i)
            glDisableVertexAttribArray(i);
    }
    void Quad() {
        NoPointers();
        glBindBuffer(GL_ARRAY_BUFFER, corners);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        ++profile::sample.draws;
    }
    void Elements(u32 first, u32 count) {
        glDrawElements(GL_TRIANGLES, count, GL_UNSIGNED_SHORT, reinterpret_cast<const void *>(first * sizeof(u16)));
        ++profile::sample.draws;
    }

    // The target is bound and holds nothing yet. Returns false when the atlas
    // is full.
    bool Draw(const GPU3D &g, GLuint target, bool foggy, auto &cache) {
        const profile::Counter began = profile::Clock();
        const u32 disp = g.RenderDispCnt, count = std::min<u32>(g.RenderNumPolygons, MaxPolygons);
        const s32 clearZ = (g.RenderClearAttr2 & 0x7fff) << 9 | 0x1ff;
        const GeoSummary &all = g.RenderSummary;
        // Z holds W in units that all polygons share.
        near = all.NearW != ~0u ? std::max<u32>(64, all.NearW) : 0;
        const bool shadows = all.Kinds & GeoPolygon::Shadow, edges = disp & 32, mist = foggy;
        const bool textured = disp & 1;
        ++stamp;
        atlas.frame = stamp;
        pointCount = looseCount = indexCount = 0;
        fresh = 0;
        if (count) {
            const auto &last = g.RenderPolygons[count - 1];
            memset(placed, 0, std::min<u32>(last.Base + last.NumVertices, 6144) * sizeof(*placed));
        }
        into = loose.get();
        u32 lastParam = ~0u, lastPalette = 0;
        const Tile *tile = nullptr;
        const auto keep = [&](u32 param, u32 palette) -> const Tile & {
            param = textured && (param & 0x1c000000) ? param & 0x3fffffff : 0;
            return Lookup(cache, param, param ? palette : 0);
        };
        if (!meshes.Collect(*g.RenderFrame, g.RenderAlphaRef, near, keep)) {
            // The buffer is full of meshes that have gone.
            meshes.Restart();
            if (!meshes.Collect(*g.RenderFrame, g.RenderAlphaRef, near, keep))
                return false;
        }
        auto find = [&](const GeoPolygon &p, bool texture = true) {
            const u32 param = texture && textured && (p.TexParam & 0x1c000000) ? p.TexParam & 0x3fffffff : 0,
                      palette = param ? p.TexPalette : 0;
            if (param != lastParam || palette != lastPalette) {
                lastParam = param;
                lastPalette = palette;
                tile = &Lookup(cache, param, palette);
            }
        };
        const auto mode = [](const GeoPolygon &p) {
            return (p.Attr & 0x4000) | ((p.Attr & 0x30) == 0x20 ? Toon : 0);
        };
        // Solid polygons, and the solid texels of translucent textures. They
        // may change places, so gather those with the same state.
        // Translucent ones come last. Do not even look at them if none has any.
        u32 total = 0, runCount = 0;
        const u32 opaque = std::min(all.Opaque, count);
        for (u32 i = 0; i < (all.Kinds & GeoPolygon::SolidTexels ? count : opaque); ++i) {
            const auto &p = g.RenderPolygons[g.RenderOrder[i]];
            if (p.Flags & (GeoPolygon::Degenerate | GeoPolygon::Shadow | GeoPolygon::ShadowMask))
                continue;
            const u32 alpha = p.Attr >> 16 & 31;
            const bool part = p.Flags & GeoPolygon::Translucent && alpha;
            if (part && alpha < 31)
                continue;
            find(p);
            const u32 state = mode(p);
            if (!runCount || batches[runs[runCount - 1].page].page != tile->page ||
                batches[runs[runCount - 1].page].mode != state) {
                u32 b = 0;
                while (b < total && (batches[b].page != tile->page || batches[b].mode != state))
                    ++b;
                if (b == total)
                    batches[total++] = {tile->page, state, 0, 0};
                runs[runCount++] = {b, 0, looseCount, 0};
            }
            const u32 before = looseCount;
            Emit(g.RenderVertices, p, *tile, part ? 30 : g.RenderAlphaRef);
            runs[runCount - 1].count += looseCount - before;
        }
        const u32 solids = total;
        // Those at equal depth last
        for (const u32 front : {0u, 0x4000u})
            for (u32 b = 0; b < solids; ++b) {
                if ((batches[b].mode & 0x4000) != front)
                    continue;
                batches[b].first = indexCount;
                for (u32 r = 0; r < runCount; ++r)
                    if (runs[r].page == b) {
                        memcpy(&indices[indexCount], &loose[runs[r].first], runs[r].count * sizeof(u16));
                        indexCount += runs[r].count;
                    }
                batches[b].count = indexCount - batches[b].first;
            }
        // The pass for the attributes keeps the last polygon at a depth, but
        // the first one is visible. So it needs all of them in reverse.
        const u32 forward = indexCount;
        if (edges || mist || shadows)
            for (u32 i = forward; i; i -= 3) {
                memcpy(&indices[indexCount], &indices[i - 3], 3 * sizeof(u16));
                indexCount += 3;
            }
        looseCount = 0;
        const u32 base = indexCount;
        into = &indices[base];
        if (all.Kinds & (GeoPolygon::Translucent | GeoPolygon::Shadow | GeoPolygon::ShadowMask)) {
            Group(g, opaque, count);
            for (u32 i = all.Kinds & (GeoPolygon::Shadow | GeoPolygon::ShadowMask) ? 0 : opaque; i < count; ++i) {
                const auto &p = g.RenderPolygons[g.RenderOrder[i]];
                if ((p.Flags & GeoPolygon::Degenerate) || !(p.Attr & 0x1f0000) ||
                    !(p.Flags & (GeoPolygon::Translucent | GeoPolygon::Shadow | GeoPolygon::ShadowMask)))
                    continue;
                const u32 kind = p.Flags & GeoPolygon::ShadowMask ? Volume : p.Flags & GeoPolygon::Shadow ? Shadow : Blended;
                find(p, kind == Blended);
                const u32 state = kind == Blended ? mode(p) | (p.Attr & 0x800) | (once[i] ? 0x800 : 0) | kind
                                                    : (p.Attr & 0x4000) | kind;
                Batch *b = total > solids ? &batches[total - 1] : nullptr;
                // The white corner is on every shared page.
                u32 page = tile->page;
                if (b && !lastParam && atlas.pages[b->page].white)
                    page = b->page;
                if (!b || b->page != page || b->mode != state) {
                    if (total == MaxPolygons)
                        return false;
                    b = &batches[total++];
                    *b = {page, state, base + looseCount, 0};
                }
                // A few steps of the depth buffer behind the one before
                Emit(g.RenderVertices, p, *tile, g.RenderAlphaRef, once[i] ? (once[i] - 1) * (4 / 16777215.f) : 0);
                b->count = base + looseCount - b->first;
            }
        }
        indexCount = base + looseCount;
        if (atlas.full)
            return false;

        if (foggy || edges || (all.Modes & 4))
            UploadRamps(g);
        glEnable(GL_DEPTH_TEST);
        glDepthMask(GL_TRUE);
        glClearDepthf(Depth(clearZ));
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        profile::sample.geometry += profile::Clock() - began;
        if (indexCount)
            Upload();
        meshes.Upload();
        glPolygonOffset(0, near > 0 ? -64 : -512);
        const Program *used = nullptr;
        u32 page = ~0u, state = ~0u, blending = ~0u;
        auto begin = [&](const Program &p) {
            if (used != &p)
                glUseProgram(p.name);
            used = &p;
        };
        auto bind = [&](Program &p, u32 n) {
            begin(p);
            const auto &at = atlas.pages[n];
            if (page != n) {
                glBindTexture(GL_TEXTURE_2D, atlas.Use(n));
                page = n;
            }
            const u32 size = at.w << 16 | at.h;
            if (p.page != size) {
                glUniform2f(p.scale, 1.f / at.w, 1.f / at.h);
                p.page = size;
            }
        };
        auto prepare = [&](const Batch &b) {
            if (state != (b.mode & ~Toon)) {
                state = b.mode & ~Toon;
                const bool blended = b.mode & Blended;
                glDepthMask(!blended || (b.mode & 0x800) ? GL_TRUE : GL_FALSE);
                glDepthFunc(b.mode & 0x4000 ? GL_LEQUAL : GL_LESS);
                (b.mode & 0x4000 ? glEnable : glDisable)(GL_POLYGON_OFFSET_FILL);
                if (blending != blended)
                    (blended ? glEnable : glDisable)(GL_BLEND);
                blending = blended;
            }
        };
        auto run = [&](const Batch &b) {
            if (!b.count)
                return;
            bind(b.mode & Toon ? toon : plain, b.page);
            prepare(b);
            Elements(b.first, b.count);
        };
        if (all.Modes & 4) {
            begin(toon);
            glUniform1f(toon.highlight, disp & 2 ? 1 : 0);
        }
        // Alpha stays associated. DISP3DCNT bit 3 off: colors are replaced.
        const GLenum rest = disp & 8 ? GL_ONE_MINUS_SRC_ALPHA : GL_ZERO;
        glBlendFuncSeparate(GL_SRC_ALPHA, rest, GL_ONE, disp & 8 ? GL_ONE_MINUS_SRC_ALPHA : GL_ZERO);
        // Which of the two kinds of vertices the pointers are for
        enum { None, Meshed, Loose } bound = None;
        auto loosely = [&] {
            if (bound == Loose || !indexCount)
                return;
            if (bound == Meshed) {
                glDisable(GL_CULL_FACE);
                glDisableVertexAttribArray(6);
            }
            bound = Loose;
            Pointers();
        };
        u32 loaded[3] = {~0u, ~0u, ~0u}; // the palette in each of the programs
        auto mesh = [&](Program &p, const Meshes::Draw &d) {
            if (bound != Meshed) {
                glEnable(GL_CULL_FACE);
                glFrontFace(GL_CW);
                meshes.Pointers();
                bound = Meshed;
            }
            bind(p, d.page);
            u32 &palette = loaded[&p == &meshPlain ? 0 : &p == &meshToon ? 1 : 2];
            if (palette != d.palette) {
                const auto &from = meshes.palettes[palette = d.palette];
                glUniform4fv(p.rows, from.used * Meshes::Rows, from.rows[0]);
            }
            Elements(d.first, d.count);
        };
        if ((all.Modes & 4) && !meshes.draws.empty()) {
            begin(meshToon);
            glUniform1f(meshToon.highlight, disp & 2 ? 1 : 0);
        }
        for (const u32 front : {0u, 0x4000u}) {
            for (const auto &d : meshes.draws)
                if ((d.mode & 0x4000) == front) {
                    const Batch b{d.page, d.mode, 0, 0};
                    prepare(b);
                    mesh(d.mode & Toon ? meshToon : meshPlain, d);
                }
            for (u32 k = 0; k < solids; ++k)
                if ((batches[k].mode & 0x4000) == front && batches[k].count) {
                    loosely();
                    run(batches[k]);
                }
        }

        if (edges || mist || shadows) {
            gpu_stats::Bind(attrFbo);
            glDisable(GL_BLEND);
            glDepthMask(GL_FALSE);
            glClearColor((clearZ >> 16) / 255.f, (clearZ >> 8 & 255) / 255.f, (clearZ & 255) / 255.f,
                         (g.RenderClearAttr1 >> 24 & 63) / 255.f);
            glClear(GL_COLOR_BUFFER_BIT);
            begin(attr);
            glUniform1f(attr.near, near);
            glDepthFunc(GL_EQUAL);
            if (!meshes.draws.empty()) {
                begin(meshAttr);
                glUniform1f(meshAttr.near, near);
            }
            for (const u32 front : {0x4000u, 0u}) {
                for (const auto &d : meshes.draws)
                    if ((d.mode & 0x4000) == front) {
                        (front ? glEnable : glDisable)(GL_POLYGON_OFFSET_FILL);
                        mesh(meshAttr, d);
                    }
                for (u32 k = solids; k--;) {
                    const Batch &b = batches[k];
                    if ((b.mode & 0x4000) != front || !b.count)
                        continue;
                    loosely();
                    bind(attr, b.page);
                    (front ? glEnable : glDisable)(GL_POLYGON_OFFSET_FILL);
                    Elements(2 * forward - b.first - b.count, b.count);
                }
            }
            glDisable(GL_CULL_FACE);
            gpu_stats::Bind(target);
            glActiveTexture(GL_TEXTURE3);
            glBindTexture(GL_TEXTURE_2D, attrs);
            glActiveTexture(GL_TEXTURE0);
            state = blending = ~0u;
            if (edges) {
                begin(edge);
                glDisable(GL_DEPTH_TEST);
                glEnable(GL_BLEND);
                glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
                glUniform4f(edge.clear, clearZ >> 16, clearZ >> 8 & 255, clearZ & 255, g.RenderClearAttr1 >> 24 & 63);
                // Antialiasing lets about half of the background through.
                glUniform1f(edge.amount, disp & 16 ? 17.f / 32 : 1);
                Quad();
                bound = None;
                glEnable(GL_DEPTH_TEST);
                glBlendFuncSeparate(GL_SRC_ALPHA, rest, GL_ONE, disp & 8 ? GL_ONE_MINUS_SRC_ALPHA : GL_ZERO);
            }
        }
        bool inside = false; // the volume texture is the target
        for (u32 k = solids; k < total; ++k) {
            const auto &b = batches[k];
            if (!b.count)
                continue;
            loosely();
            if (b.mode & Volume) {
                if (!inside) {
                    gpu_stats::Bind(volumeFbo);
                    glClearColor(0, 0, 0, 0);
                    glClear(GL_COLOR_BUFFER_BIT);
                    inside = true;
                }
                // Where a volume fails the depth test, something is in it.
                begin(volume);
                glDisable(GL_BLEND);
                glDisable(GL_POLYGON_OFFSET_FILL);
                glDepthMask(GL_FALSE);
                glDepthFunc(GL_GEQUAL);
                state = blending = ~0u;
                Elements(b.first, b.count);
                continue;
            }
            if (inside) {
                gpu_stats::Bind(target);
                glActiveTexture(GL_TEXTURE2);
                glBindTexture(GL_TEXTURE_2D, volumes);
                glActiveTexture(GL_TEXTURE0);
                inside = false;
            }
            if (b.mode & Shadow) {
                begin(shadow);
                glEnable(GL_BLEND);
                glDisable(GL_POLYGON_OFFSET_FILL);
                glDepthMask(GL_FALSE);
                glDepthFunc(GL_LESS);
                state = blending = ~0u;
                Elements(b.first, b.count);
            } else
                run(b);
        }
        if (inside)
            gpu_stats::Bind(target);
        glDisable(GL_CULL_FACE);
        glDisable(GL_POLYGON_OFFSET_FILL);
        glDepthMask(GL_TRUE);
        glDisable(GL_DEPTH_TEST);
        if (mist && !(disp & 0x40)) {
            begin(fog);
            glEnable(GL_BLEND);
            glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
            const u32 c = Expand(g.RenderFogColor);
            glUniform3f(fog.color, (c & 255) / 63.f, (c >> 8 & 255) / 63.f, (c >> 16) / 63.f);
            glUniform2f(fog.range, g.RenderFogOffset, float(1u << g.RenderFogShift) / 131072.f);
            Quad();
        }
        NoPointers();
        glDisable(GL_BLEND);
        return true;
    }
};
} // namespace belle::raster
