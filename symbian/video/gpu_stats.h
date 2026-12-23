// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "../app/profile.h"
#include <GLES2/gl2.h>
#include <EGL/egl.h>
#include <e32debug.h>
#include <cstring>

namespace belle::gpu_stats {
// A single context owns these objects. Avoid a round trip through the
// default framebuffer between offscreen passes on tile-based GPUs.
inline GLuint target = 0;
inline void Bind(GLuint fb) {
    if (fb == target)
        return;
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    target = fb;
    ++profile::sample.switches;
}

template <class T> inline T Function(const char *name) {
    return reinterpret_cast<T>(eglGetProcAddress(name));
}

struct Queries {
    static constexpr GLenum elapsed = 0x88BF, ready = 0x8867, result = 0x8866, disjoint = 0x8FBB;
    static constexpr int capacity = 6;
    using DiscardFn = void (*)(GLenum, GLsizei, const GLenum *);
    using CreateFn = void (*)(GLsizei, GLuint *);
    using DeleteFn = void (*)(GLsizei, const GLuint *);
    using GetFn = void (*)(GLuint, GLenum, GLuint *);
    using BeginFn = void (*)(GLenum, GLuint);
    using EndFn = void (*)(GLenum);
    DiscardFn discard = nullptr;
    DeleteFn destroy = nullptr;
    GetFn get = nullptr;
    BeginFn begin = nullptr;
    EndFn end = nullptr;
    GLuint id[capacity]{};
    unsigned head = 0, pending = 0, invalid = 0;
    bool running = false;

    void Init(const char *extensions) {
        if (!extensions)
            return;
        auto has = [&](const char *name) {
            const auto n = strlen(name);
            const char *p = extensions;
            while ((p = strstr(p, name))) {
                if ((p == extensions || p[-1] == ' ') && (!p[n] || p[n] == ' '))
                    return true;
                p += n;
            }
            return false;
        };
        if (has("GL_EXT_discard_framebuffer"))
            discard = Function<DiscardFn>("glDiscardFramebufferEXT");
        if (has("GL_EXT_disjoint_timer_query")) {
            auto create = Function<CreateFn>("glGenQueriesEXT");
            destroy = Function<DeleteFn>("glDeleteQueriesEXT");
            get = Function<GetFn>("glGetQueryObjectuivEXT");
            begin = Function<BeginFn>("glBeginQueryEXT");
            end = Function<EndFn>("glEndQueryEXT");
            if (create && destroy && get && begin && end)
                create(capacity, id);
        }
        // Core symbols need not be exported via EGL. Do not infer a
        // precision or timer result from a missing entry point.
        auto precision =
            Function<void (*)(GLenum, GLenum, GLint *, GLint *)>("glGetShaderPrecisionFormat");
        GLint range[2]{}, bits = -1;
        if (precision)
            precision(GL_FRAGMENT_SHADER, GL_HIGH_FLOAT, range, &bits);
        RDebug::Printf("melonDS capabilities discard=%d timer=%d highpBits=%d", int(!!discard),
                       int(!!id[0]), bits);
    }
    void Start() {
        if (!id[0] || !profile::enabled || running)
            return;
        GLint lost = 0;
        glGetIntegerv(disjoint, &lost);
        if (lost)
            invalid = pending;
        while (pending) {
            GLuint available = 0;
            get(id[head], ready, &available);
            if (!available)
                break;
            GLuint ns = 0;
            if (invalid)
                --invalid;
            else {
                get(id[head], result, &ns);
                // A 32-bit result saturates after 4.29 seconds.
                if (ns != ~0u) {
                    profile::sample.gpuUs += ns / 1000;
                    ++profile::sample.timed;
                }
            }
            head = (head + 1) % capacity;
            --pending;
        }
        if (pending == capacity || lost)
            return;
        begin(elapsed, id[(head + pending) % capacity]);
        running = true;
    }
    void End() {
        if (!running)
            return;
        end(elapsed);
        running = false;
        ++pending;
    }
    ~Queries() {
        End();
        if (id[0])
            destroy(capacity, id);
    }
};
} // namespace belle::gpu_stats
