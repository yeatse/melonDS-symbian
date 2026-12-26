// SPDX-License-Identifier: GPL-3.0-or-later
#include "raster.h"
#include "../app/display.h"
#include "compose.h"
#include "../app/profile.h"
#include "gpu_stats.h"
#include "guard.h"
#include "scene.h"
#include "GPU3D_Texcache.h"
#include <GLES2/gl2.h>
#include <e32debug.h>
#include <algorithm>
#include <cstring>
#include <memory>
#include <vector>

namespace belle::raster {
using namespace melonDS;
namespace {
struct Raster {
    GPU3D &g;
    GLenum depthFormat = GL_DEPTH_COMPONENT16;
    GLuint target = 0, depth = 0, fb = 0;
    Atlas atlas;
    Texcache<Atlas::Loader, u32> cache;
    u32 image[192][256];
    u32 *pixels = nullptr;
    unsigned pitch = 0;
    bool current = false, raw = false;
    // The previous frame needed the 3D pixels on the CPU, and the image
    // which still has to reach the texture if the mixer samples it.
    bool wanted = false;
    const u32 *deferred = nullptr;
    u32 revision = 0, seen = 0;
    std::unique_ptr<Scene> scene;
    bool premultiplied = false;
    gpu_stats::Queries timer;
    u32 *software = nullptr;
    explicit Raster(GPU &gpu) : g(gpu.GPU3D), cache(gpu, Atlas::Loader{&atlas}) {}
    ~Raster() {
        gpu_stats::Bind(0);
        if (fb)
            glDeleteFramebuffers(1, &fb);
        if (depth)
            glDeleteRenderbuffers(1, &depth);
        if (target)
            glDeleteTextures(1, &target);
    }
    bool Init() {
        ResetTextures();
        // A new page takes the phone up to 40 ms, too long during a game.
        for (bool hot : {false, false, true}) {
            const u32 side = hot ? Atlas::HotSide : Atlas::Side;
            if (atlas.AddPage(side, side, hot))
                atlas.Whiten(atlas.pages.back());
        }
        glGenTextures(1, &target);
        glBindTexture(GL_TEXTURE_2D, target);
        for (GLenum filter : {GL_TEXTURE_MIN_FILTER, GL_TEXTURE_MAG_FILTER})
            glTexParameteri(GL_TEXTURE_2D, filter, GL_NEAREST);
        for (GLenum wrap : {GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T})
            glTexParameteri(GL_TEXTURE_2D, wrap, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 256, 192, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glGenFramebuffers(1, &fb);
        gpu_stats::Bind(fb);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
        glGenRenderbuffers(1, &depth);
        glBindRenderbuffer(GL_RENDERBUFFER, depth);
        const char *extensions = reinterpret_cast<const char *>(glGetString(GL_EXTENSIONS));
        timer.Init(extensions);
        const bool depth24 = extensions && std::strstr(extensions, "GL_OES_depth24");
        if (depth24)
            depthFormat = 0x81a6;
        glRenderbufferStorage(GL_RENDERBUFFER, depthFormat, 256, 192);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth);
        GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        GLenum error = glGetError();
        if (depthFormat != GL_DEPTH_COMPONENT16 && (status != GL_FRAMEBUFFER_COMPLETE || error)) {
            depthFormat = GL_DEPTH_COMPONENT16;
            glRenderbufferStorage(GL_RENDERBUFFER, depthFormat, 256, 192);
            status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
            error = glGetError();
        }
        glBindRenderbuffer(GL_RENDERBUFFER, 0);
        gpu_stats::Bind(0);
        guard::Log("FBO status=%x depth=%u err=%x", status, depthFormat == GL_DEPTH_COMPONENT16 ? 16 : 24, error);
        if (status != GL_FRAMEBUFFER_COMPLETE || error)
            return false;
        scene.reset(new (std::nothrow) Scene(atlas));
        return scene && scene->Init(depth);
    }
    void ResetTextures() {
        cache.Reset();
        atlas.Clear();
        atlas.AddPage(Atlas::Side, Atlas::Side, false);
        atlas.Whiten(atlas.pages[0]);
    }
    // Games leave fog on with a start at the far plane, where nothing is.
    bool FogVisible() const {
        const u32 offset = g.RenderFogOffset;
        if (g.RenderFogDensityTable[0])
            return true;
        if ((g.RenderClearAttr1 & 0x8000) && (g.RenderClearAttr2 & 0x7fff) * 0x200 + 0x1ff >= offset)
            return true;
        return g.RenderSummary.FoggyDepth >= s32(offset);
    }
    // Fog of the clear plane
    u32 ClearDensity() const {
        const u32 z = (g.RenderClearAttr2 & 0x7fff) * 0x200 + 0x1ff;
        u32 id = 0, fraction = 0;
        if (z >= g.RenderFogOffset) {
            const u32 v = ((z - g.RenderFogOffset) >> 2) << g.RenderFogShift;
            id = std::min(v >> 17, 32u);
            fraction = id < 32 ? v & 0x1ffff : 0;
        }
        const u32 d = (g.RenderFogDensityTable[id] * (0x20000 - fraction) + g.RenderFogDensityTable[id + 1] * fraction) >> 17;
        return d >= 127 ? 128 : d;
    }
    bool Draw() {
        gpu_stats::Bind(fb);
        glViewport(0, 0, 256, 192);
        glDisable(GL_DITHER);
        glDisable(GL_BLEND);
        auto expand = [](u32 v) {
            v &= 31;
            return v ? float(v * 2 + 1) / 63.f : 0.f;
        };
        const u32 clear = g.RenderClearAttr1;
        const bool foggy = (g.RenderDispCnt & 0x80) && FogVisible();
        float color[] = {expand(clear), expand(clear >> 5), expand(clear >> 10), ((clear >> 16) & 31) / 31.f};
        // The fog pass only changes colors, so the clear plane, which may be
        // transparent, takes its fog here.
        if ((g.RenderDispCnt & 0x80) && (clear & 0x8000)) {
            const float d = ClearDensity() / 128.f;
            const u32 c = g.RenderFogColor;
            const float f[] = {expand(c), expand(c >> 5), expand(c >> 10), ((c >> 16) & 31) / 31.f};
            for (int i = (g.RenderDispCnt & 0x40) ? 3 : 0; i < 4; i++)
                color[i] += (f[i] - color[i]) * d;
        }
        glClearColor(color[0] * color[3], color[1] * color[3], color[2] * color[3], color[3]);
        const bool ok = scene->Draw(g, fb, foggy, cache);
        // Everything else draws from plain memory.
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
        // The depth need not leave the tile memory of the GPU.
        if (timer.discard) {
            const GLenum attachment = GL_DEPTH_ATTACHMENT;
            timer.discard(GL_FRAMEBUFFER, 1, &attachment);
        }
        return ok;
    }
    void Read(u32 *dst, u32 stride) {
        profile::Timer timer(profile::sample.readback);
        {
            guard::Use use(guard::Readback);
            glReadPixels(0, 0, 256, 192, GL_RGBA, GL_UNSIGNED_BYTE, image);
        }
        for (unsigned y = 0; y < 192; ++y, dst += stride)
            for (unsigned x = 0; x < 256; ++x) {
                const u32 p = image[y][x];
                const u32 a = p >> 24;
                auto unpack = [a](u32 v) {
                    return (a >> 3) == 31 ? (v & 255) >> 2
                           : a            ? std::min(63u, ((v & 255) * 255 + a * 2) / (a * 4))
                                          : 0u;
                };
                dst[x] = unpack(p) | (unpack(p >> 8) << 8) | (unpack(p >> 16) << 16) | ((a >> 3) << 24);
            }
    }
};
std::unique_ptr<Raster> renderer;
} // namespace
void StartTimer() {
    if (renderer)
        renderer->timer.Start();
}
void EndTimer() {
    if (renderer)
        renderer->timer.End();
}
bool Start(GPU &gpu) {
    renderer.reset(new (std::nothrow) Raster(gpu));
    if (renderer && renderer->Init() && compose::Start(gpu))
        return true;
    Stop();
    return false;
}
void Prove() {
    Atlas atlas;
    std::unique_ptr<Scene> scene(new Scene(atlas));
    scene->Programs();
}
void Stop() {
    compose::Stop();
    renderer.reset();
}
bool UpdateTextures() {
    u8 dirty;
    return renderer->cache.Update(dirty);
}
// The next frame overwrites the source, but not before compose::Finish.
static void FlushSoftware(Raster &r) {
    for (int y = 0; y < 192; ++y)
        memcpy(r.image[y], r.deferred + y * r.pitch, 256 * sizeof(u32));
    glBindTexture(GL_TEXTURE_2D, r.target);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 192, GL_RGBA, GL_UNSIGNED_BYTE, r.image);
    profile::sample.softBytes += sizeof(r.image);
    r.deferred = nullptr;
}
unsigned Target() {
    return renderer && (renderer->pixels || renderer->raw) ? renderer->target : 0;
}
unsigned Texture() {
    const unsigned name = Target();
    if (name && renderer->deferred)
        FlushSoftware(*renderer);
    return name;
}
void EnsurePixels() {
    if (!Target())
        return;
    auto &r = *renderer;
    r.wanted = true;
    if (r.current)
        return;
    gpu_stats::Bind(r.fb);
    r.Read(r.pixels, r.pitch);
    gpu_stats::Bind(0);
    ++profile::sample.reads;
    r.current = true;
}
static void FinishRaster(Raster &r) {
    r.pixels = r.software;
    r.current = false;
    // No glGetError here: it waits for the GPU. Only the stage trials ask.
    ++profile::sample.glFrames;
}
bool Render(u32 *dst, unsigned stride) {
    if (!renderer || guard::Lost())
        return false;
    // Even if VCOUNT was rewritten, complete reads from the old target
    // before starting the next frame in the same FBO.
    compose::Finish();
    auto &r = *renderer;
    r.pixels = nullptr;
    r.raw = r.premultiplied = false;
    r.deferred = nullptr;
    r.software = dst;
    const bool wanted = r.wanted;
    r.wanted = false;
    r.pitch = stride;
    ++r.revision;
    // The clear plane is a bitmap in texture memory. Hardly any game uses it.
    r.g.KeepMeshes = !(r.g.RenderDispCnt & 0x4000);
    if (!r.g.KeepMeshes) {
        ++profile::sample.clearBitmap;
        return false;
    }
    // Do not clear on the GPU merely to read the clear color back.
    if (wanted && !r.g.RenderNumPolygons && r.g.RenderFrame->Instances.empty())
        return false;
    guard::Use use(guard::Triangles);
    // Start over with empty pages when the atlas is full. They hold more than
    // the DS has memory for, unless many palettes share textures.
    bool drawn = r.Draw();
    if (!drawn) {
        r.ResetTextures();
        drawn = r.Draw();
    }
    if (!drawn) {
        r.ResetTextures();
        gpu_stats::Bind(0);
        return false;
    }
    FinishRaster(r);
    return r.premultiplied = true;
}
int Encoding() {
    return renderer && renderer->premultiplied ? 2 : renderer && renderer->raw ? 1 : 0;
}
unsigned Revision() {
    return renderer ? renderer->revision : 0;
}
void UploadSoftware(const u32 *colors, unsigned pitch) {
    if (!renderer || guard::Lost())
        return;
    auto &r = *renderer;
    r.deferred = colors;
    r.pitch = pitch;
    r.current = r.raw = true;
    r.premultiplied = false;
}
} // namespace belle::raster
