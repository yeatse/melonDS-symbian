// SPDX-License-Identifier: GPL-3.0-or-later
// Part of main.cpp: how much of the second-level cache is left while the GPU
// works, and what it costs to let the GPU transform vertices.
namespace gl {
using namespace symbian::api;
std::unique_ptr<display::WindowSurface> window;
std::unique_ptr<display::GlesWindowContext> context;
GLuint noise, target, depth, frame;

GLuint Compile(GLenum type, const char *source) {
    const GLuint id = glCreateShader(type);
    glShaderSource(id, 1, &source, nullptr);
    glCompileShader(id);
    GLint ok = 0;
    glGetShaderiv(id, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[256] = {};
        glGetShaderInfoLog(id, sizeof(log) - 1, nullptr, log);
        Log("shader: %s", log);
    }
    return id;
}
GLuint Program(const char *vertex, const char *fragment) {
    const GLuint id = glCreateProgram();
    glAttachShader(id, Compile(GL_VERTEX_SHADER, vertex));
    glAttachShader(id, Compile(GL_FRAGMENT_SHADER, fragment));
    static const char *const names[] = {"a", "b", "c", "d"};
    for (int i = 0; i < 4; ++i)
        glBindAttribLocation(id, i, names[i]);
    glLinkProgram(id);
    glUseProgram(id);
    return id;
}
void Colour(float r, float g, float b) {
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glClearColor(r, g, b, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    (void)context->Swap();
}
bool Open() {
    auto w = display::WindowSurface::CreateUnique("CPU Probe");
    if (!w.ok())
        return false;
    window = std::move(*w);
    auto c = display::GlesWindowContext::CreateUnique(window.get(), 2);
    if (!c.ok())
        return false;
    context = std::move(*c);
    if (!context->MakeCurrent().ok())
        return false;
    Colour(.1f, .1f, .4f); // blue: working
    static unsigned char pixels[256 * 256 * 4];
    for (auto &p : pixels)
        p = (unsigned char)Random(256);
    glGenTextures(1, &noise);
    glGenTextures(1, &target);
    for (const GLuint id : {target, noise}) {
        glBindTexture(GL_TEXTURE_2D, id);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 256, 256, 0, GL_RGBA, GL_UNSIGNED_BYTE, id == noise ? pixels : nullptr);
    }
    glGenRenderbuffers(1, &depth);
    glBindRenderbuffer(GL_RENDERBUFFER, depth);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, 256, 256);
    glGenFramebuffers(1, &frame);
    glBindFramebuffer(GL_FRAMEBUFFER, frame);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        return false;
    glViewport(0, 0, 256, 192);
    return true;
}
void Finish() {
    Colour(.1f, .5f, .1f); // green: finished
    User::After(4000000);
}

// Loads from memory while full-screen layers are being drawn.
void Shared() {
    Program("attribute vec4 a;varying vec2 v;void main(){gl_Position=vec4(a.xy,0.,1.);v=a.zw;}",
            "precision highp float;varying vec2 v;uniform sampler2D t;void main(){gl_FragColor=texture2D(t,v)*.5;}");
    static const float quad[] = {-1, -1, 0, 0, 1, -1, 1, 0, -1, 1, 0, 1, 1, 1, 1, 1};
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, quad);
    glBindTexture(GL_TEXTURE_2D, noise);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    const u32 begin = Now();
    for (int i = 0; i < 64; ++i)
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glFinish();
    Log("64 layers take %u us", Now() - begin);
    for (const u32 kb : {16u, 32u, 64u, 96u, 128u, 192u, 256u}) {
        const u32 n = kb * 1024 / 32;
        Shuffle(n, true);
        for (u32 i = 0; i < n; ++i)
            data[order[i] * Line] = u32(data + order[(i + 1) % n] * Line);
        u32 result[2], left = 0;
        for (const int busy : {0, 1}) {
            u32 time = 0, count = 0;
            for (int round = 0; round < 6; ++round) {
                if (busy) {
                    for (int i = 0; i < 128; ++i)
                        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
                    glFlush();
                }
                u32 p = u32(data);
                for (u32 i = n / 4; i; --i) // warm
                    asm volatile("ldr %0,[%0]\n ldr %0,[%0]\n ldr %0,[%0]\n ldr %0,[%0]" : "+r"(p));
                const u32 start = Now();
                do {
                    for (u32 i = n / 4; i; --i)
                        asm volatile("ldr %0,[%0]\n ldr %0,[%0]\n ldr %0,[%0]\n ldr %0,[%0]" : "+r"(p));
                    count += n;
                } while (Now() - start < 8000);
                time += Now() - start;
                const u32 wait = Now();
                if (busy)
                    glFinish();
                left += busy ? Now() - wait : 0;
            }
            result[busy] = u32(std::uint64_t(time) * 1000000 / count);
        }
        Log("random %u KB: GPU idle %u ps, GPU busy %u ps (it went on for %u us)", kb, result[0], result[1], left / 6);
    }
    glDisable(GL_BLEND);
}

struct Vertex {
    short x, y, z, matrix;
    short u, v;
    unsigned char colour[4];
};
constexpr int Triangles = 1024;
// Time of the calls alone and of the finished picture, mean of 24 frames.
template <class F> void Measure(const char *name, int draws, F &&issue) {
    u32 calls = 0, all = 0;
    for (int i = -4; i < 24; ++i) {
        const u32 start = Now();
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        issue(i & 1);
        glFlush();
        const u32 issued = Now();
        glFinish();
        if (i >= 0) {
            calls += issued - start;
            all += Now() - start;
        }
    }
    const GLenum error = glGetError();
    Log("%s, %d draws: calls %u us, finished %u us%s", name, draws, calls / 24, all / 24, error ? " GL ERROR" : "");
}
void Geometry() {
    // The GPU transforms: each vertex names one of 30 matrices of three rows.
    const GLuint moving = Program(
        "attribute vec4 a;attribute vec2 b;attribute vec4 c;uniform vec4 m[90];uniform vec4 p[4];varying vec2 v;varying vec4 k;"
        "void main(){int i=int(a.w);vec4 q=vec4(a.xyz,1.);"
        "vec4 e=vec4(dot(q,m[i]),dot(q,m[i+1]),dot(q,m[i+2]),1.);"
        "gl_Position=vec4(dot(e,p[0]),dot(e,p[1]),dot(e,p[2]),dot(e,p[3]));v=b;k=c;}",
        "precision highp float;varying vec2 v;varying vec4 k;uniform sampler2D t;void main(){gl_FragColor=texture2D(t,v)*k;}");
    const GLint rows = glGetUniformLocation(moving, "m"), view = glGetUniformLocation(moving, "p");
    static const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    static float matrices[90][4];
    for (int i = 0; i < 90; ++i)
        matrices[i][i % 3] = 1.f / 4096;
    glUniform4fv(view, 4, identity);
    static Vertex list[Triangles * 3];
    static unsigned short index[Triangles * 3];
    for (int i = 0; i < Triangles * 3; ++i) {
        const int cx = int(Random(7600)) - 3800, cy = int(Random(7600)) - 3800;
        static int x, y;
        if (i % 3 == 0)
            x = cx, y = cy;
        list[i] = {short(x + (i % 3 == 1) * 400), short(y + (i % 3 == 2) * 400), short(int(Random(8000)) - 4000),
                   short(i / 3 % 30 * 3), short(i % 3 == 1), short(i % 3 == 2), {255, 200, 100, 255}};
        index[i] = i;
    }
    GLuint buffers[4];
    glGenBuffers(4, buffers);
    glBindBuffer(GL_ARRAY_BUFFER, buffers[0]);
    glBufferData(GL_ARRAY_BUFFER, sizeof(list), list, GL_STATIC_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buffers[1]);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(index), index, GL_STATIC_DRAW);
    const auto pointers = [] {
        glVertexAttribPointer(0, 4, GL_SHORT, GL_FALSE, sizeof(Vertex), nullptr);
        glVertexAttribPointer(1, 2, GL_SHORT, GL_FALSE, sizeof(Vertex), reinterpret_cast<void *>(8));
        glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(Vertex), reinterpret_cast<void *>(12));
    };
    for (int i = 0; i < 3; ++i)
        glEnableVertexAttribArray(i);
    pointers();
    glEnable(GL_DEPTH_TEST);
    const auto draw = [&](int draws, int vectors) {
        return [=](int) {
            for (int i = 0; i < draws; ++i) {
                if (vectors)
                    glUniform4fv(rows, vectors, matrices[0]);
                const int n = Triangles / draws * 3;
                glDrawElements(GL_TRIANGLES, n, GL_UNSIGNED_SHORT, reinterpret_cast<void *>(i * n * 2));
            }
        };
    };
    glUniform4fv(rows, 90, matrices[0]);
    Measure("GPU transforms 3072 vertices, fixed matrices", 1, draw(1, 0));
    Measure("GPU transforms 3072 vertices, 30 matrices each", 1, draw(1, 90));
    Measure("GPU transforms 3072 vertices, 30 matrices each", 4, draw(4, 90));
    Measure("GPU transforms 3072 vertices, 30 matrices each", 16, draw(16, 90));
    Measure("GPU transforms 3072 vertices, 1 matrix each", 16, draw(16, 3));
    Measure("GPU transforms 3072 vertices, 1 matrix each", 64, draw(64, 3));
    Measure("GPU transforms 3072 vertices, fixed matrices", 64, draw(64, 0));
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buffers[2]);
    Measure("the same with new indices per frame", 1, [&](int) {
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(index), index, GL_STREAM_DRAW);
        draw(1, 90)(0);
    });
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buffers[1]);
    glBindBuffer(GL_ARRAY_BUFFER, buffers[3]);
    pointers();
    Measure("new vertices per frame, 48 KB", 1, [&](int) {
        glBufferData(GL_ARRAY_BUFFER, sizeof(list), list, GL_STREAM_DRAW);
        draw(1, 0)(0);
    });
    Measure("new vertices per frame, 48 KB, two buffers in turn", 1, [&](int) {
        static int turn;
        glBindBuffer(GL_ARRAY_BUFFER, buffers[turn++ % 2 ? 3 : 0]);
        pointers();
        glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(list), list);
        draw(1, 0)(0);
    });
    // A large buffer that stays, and a mesh added to it now and then while
    // the frame before may still be drawn from it.
    constexpr int Large = 1 << 20;
    glBindBuffer(GL_ARRAY_BUFFER, buffers[3]);
    glBufferData(GL_ARRAY_BUFFER, Large, nullptr, GL_STATIC_DRAW);
    glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(list), list);
    pointers();
    Measure("vertices in a buffer of 1 MB", 1, draw(1, 90));
    for (const int bytes : {2048, 16384}) {
        u32 worst = 0, sum = 0;
        char name[80];
        snprintf(name, sizeof(name), "1 MB buffer, %d bytes written in each frame", bytes);
        Measure(name, 1, [&](int) {
            static int at;
            const u32 start = Now();
            glBufferSubData(GL_ARRAY_BUFFER, sizeof(list) + (at++ % 32) * 16384, bytes, list);
            const u32 took = Now() - start;
            worst = std::max(worst, took);
            sum += took;
            draw(1, 90)(0);
        });
        Log("  writing alone: mean %u us, worst %u us", sum / 28, worst);
        // Without waiting for the GPU between the frames
        sum = worst = 0;
        for (int i = 0; i < 24; ++i) {
            glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
            draw(4, 90)(0);
            glFlush();
            const u32 start = Now();
            glBufferSubData(GL_ARRAY_BUFFER, sizeof(list) + i * 16384, bytes, list);
            const u32 took = Now() - start;
            worst = std::max(worst, took);
            sum += took;
        }
        glFinish();
        Log("  while the GPU draws from it: mean %u us, worst %u us", sum / 24, worst);
    }
    glDisable(GL_DEPTH_TEST);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
}
void Run() {
    Log("begin cache shared with the GPU");
    Shared();
    Log("begin geometry");
    Geometry();
}
} // namespace gl
