// SPDX-License-Identifier: GPL-3.0-or-later
#include "guard.h"
#include "gpu_stats.h"
#include "../app/paths.h"
#include "../app/profile.h"
#include <GLES2/gl2.h>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <e32debug.h>
#include <e32std.h>
#include <f32file.h>
#include <memory>
#include <string>

namespace belle::guard {
using namespace melonDS;
namespace {
bool lost;
#ifdef MELONDS_DIAGNOSTICS
// Bump when a stage changes enough to deserve another trial on the phone.
constexpr char Header[] = "melonds-gpu 2\n";
constexpr const char *names[Count] = {"present",  "mixer",     "sprites", "readback",
                                      "triangles", "feedback", "capture"};
// Ask twice: drivers may defer part of the first draw's allocations.
constexpr unsigned Trial = 2;
RFs fs;
RFile journal, log;
bool hasJournal, hasLog;
enum State : u8 { Unknown, Started, Good, Failed };
State state[Count];
u8 uses[Count];
// Shaders by title and a hash of their source, so that a changed one gets
// another trial.
struct Shader {
    char name[40];
    State state;
    bool hung;
} shaders[96];
unsigned shaderCount;
bool proving;
const char *volatile place = "core";
constexpr TInt JournalSize = 16 * 1024;

void Append(RFile &file, const char *text) {
    // A battery pull must not lose the line which explains it.
    TInt end = 0;
    if (file.Seek(ESeekEnd, end) == KErrNone &&
        file.Write(TPtrC8(reinterpret_cast<const TUint8 *>(text), TInt(strlen(text)))) == KErrNone)
        file.Flush();
}
// Lines from Note: one half is being written while the other one fills.
struct Notes {
    char text[2][4096];
    TInt used = 0;
    unsigned fill = 0;
    bool busy = false;
    TRequestStatus written, flushed;
    TThreadId owner;

    void Start() {
        if (!used)
            return;
        TInt end = 0;
        log.Seek(ESeekEnd, end);
        // The file server takes them one after the other.
        log.Write(TPtrC8(reinterpret_cast<const TUint8 *>(text[fill]), used), written);
        log.Flush(flushed);
        busy = true;
        used = 0;
        fill ^= 1;
    }
    void Finish() {
        if (!busy)
            return;
        User::WaitForRequest(written);
        User::WaitForRequest(flushed);
        busy = false;
    }
    void Add(const char *line, TInt length) {
        if (busy && written != KRequestPending && flushed != KRequestPending)
            Finish();
        if (used + length > TInt(sizeof(text[0]))) {
            Finish();
            Start();
        }
        memcpy(text[fill] + used, line, length);
        used += length;
        if (!busy)
            Start();
    }
    // Everything is on the card after this.
    void Settle() {
        if (RThread().Id() != owner)
            return;
        Finish();
        Start();
        Finish();
    }
} notes;
// Returns the length with the line break, 0 if there is nothing to write.
TInt Format(char (&line)[400], const char *format, va_list args) {
    if (vsnprintf(line, sizeof(line) - 1, format, args) < 0)
        return 0;
    RDebug::Printf("melonDS %s", line);
    const size_t end = strlen(line);
    line[end] = '\n';
    line[end + 1] = 0;
    return hasLog ? end + 1 : 0;
}
State Meaning(const char *what) {
    return !strcmp(what, "begin") ? Started : !strcmp(what, "good") ? Good : !strcmp(what, "left") ? Unknown : Failed;
}
Shader *Find(const char *name) {
    for (unsigned i = 0; i < shaderCount; ++i)
        if (!strcmp(shaders[i].name, name))
            return &shaders[i];
    if (strlen(name) >= sizeof(shaders->name))
        return nullptr;
    // Every version leaves the names of its shaders. The oldest make room.
    constexpr unsigned Room = sizeof(shaders) / sizeof(*shaders);
    static unsigned oldest;
    Shader &shader = shaderCount < Room ? shaders[shaderCount++] : shaders[oldest++ % Room];
    shader = {};
    strcpy(shader.name, name);
    return &shader;
}
void Record(const char *what, const char *name) {
    if (!hasJournal)
        return;
    char line[64];
    snprintf(line, sizeof(line), "%s %s\n", what, name);
    Append(journal, line);
}
void ReadJournal() {
    TInt size = 0;
    std::unique_ptr<char[]> text(new (std::nothrow) char[JournalSize + 1]());
    if (!text)
        return;
    TPtr8 out(reinterpret_cast<TUint8 *>(text.get()), JournalSize);
    if (journal.Size(size) == KErrNone && size <= JournalSize &&
        (!size || journal.Read(0, out) == KErrNone) &&
        !strncmp(text.get(), Header, sizeof(Header) - 1)) {
        for (char *line = strtok(text.get() + sizeof(Header) - 1, "\n"); line; line = strtok(nullptr, "\n")) {
            char *name = strchr(line, ' ');
            if (!name)
                continue;
            *name++ = 0;
            if (strchr(name, '.')) {
                if (Shader *shader = Find(name))
                    shader->state = Meaning(line);
                continue;
            }
            for (unsigned i = 0; i < Count; ++i)
                if (!strcmp(name, names[i]))
                    state[i] = Meaning(line);
        }
        return;
    }
    journal.SetSize(0);
    Append(journal, Header);
}
void Error(Stage stage, unsigned error) {
    lost = true;
    state[stage] = Failed;
    Record("failed", names[stage]);
    Log("GL error %x in %s, f=%u", error, names[stage], unsigned(profile::frame));
}
#endif
} // namespace

#ifdef MELONDS_DIAGNOSTICS
void Log(const char *format, ...) {
    char line[400];
    va_list args;
    va_start(args, format);
    const TInt length = Format(line, format, args);
    va_end(args);
    if (!length)
        return;
    notes.Settle();
    Append(log, line);
}
void Note(const char *format, ...) {
    char line[400];
    va_list args;
    va_start(args, format);
    const TInt length = Format(line, format, args);
    va_end(args);
    if (length)
        notes.Add(line, length);
}

void Open() {
    if (fs.Connect() != KErrNone)
        return;
    notes.owner = RThread().Id();
    const TFileName logName(paths::Data(_L("log.txt")));
    const TUint mode = EFileWrite | EFileShareAny;
    auto open = [&](RFile &file, const TDesC &name) {
        TInt err = file.Open(fs, name, mode);
        if (err == KErrNotFound)
            err = file.Create(fs, name, mode);
        return err == KErrNone;
    };
    // Keep the previous sessions. The one before a hang is what matters.
    TEntry entry;
    if (fs.Entry(logName, entry) == KErrNone && entry.iSize > 256 * 1024)
        fs.Replace(logName, paths::Data(_L("log-old.txt")));
    hasLog = open(log, logName);
    hasJournal = open(journal, paths::Data(_L("gpu.txt")));
    TTime t;
    t.HomeTime();
    const TDateTime d = t.DateTime();
    Log("start %04d-%02d-%02d %02d:%02d commit " MELONDS_COMMIT, d.Year(), int(d.Month()) + 1,
        d.Day() + 1, d.Hour(), d.Minute());
    if (hasJournal)
        ReadJournal();
    for (unsigned i = 0; i < Count; ++i) {
        if (state[i] == Started) {
            // Neither good nor failed: the last run never came back.
            Record("hung", names[i]);
            Log("GPU stage %s hung in an earlier run", names[i]);
        }
        if (state[i] != Good)
            state[i] = Unknown;
    }
    for (unsigned i = 0; i < shaderCount; ++i) {
        auto &shader = shaders[i];
        if (shader.state == Started) {
            shader.state = Failed;
            shader.hung = true;
            Record("hung", shader.name);
        }
    }
}

void Close() {
    // The application is leaving normally, so nothing on trial hung.
    for (unsigned i = 0; i < Count; ++i)
        if (state[i] == Started)
            Record("left", names[i]);
    Log("exit");
}

const char *Place() { return place; }
void Begin(Stage stage) {
    place = names[stage];
    if (uses[stage] >= Trial || state[stage] == Good || state[stage] == Started)
        return;
    state[stage] = Started;
    Record("begin", names[stage]);
}
void End(Stage stage) {
    place = "core";
    if (lost || uses[stage] >= Trial)
        return;
    ++uses[stage];
    // Ask before anything else: glFinish after a failed draw can hang.
    auto error = glGetError();
    if (!error) {
        glFinish();
        error = glGetError();
    }
    if (error)
        Error(stage, error);
    else if (state[stage] == Started && uses[stage] < Trial) {
        // It came back. Do not blame it for whatever happens until the next use.
        state[stage] = Unknown;
        Record("left", names[stage]);
    } else if (uses[stage] == Trial && state[stage] == Started) {
        state[stage] = Good;
        Record("good", names[stage]);
        Log("GPU stage %s good, f=%u", names[stage], unsigned(profile::frame));
    }
}
#endif

bool Lost() { return lost; }

namespace {
#ifdef MELONDS_COARSE_DIVISION
// VideoCore multiplies by an approximate reciprocal, so 8/8 can be a little
// less than 1 and mod(8,8) nearly 8. Desktop GPUs divide exactly and hide it.
// This test build rewrites the divisions of a shader to be off by the same
// kind of error. The option holds the relative error in units of 2^-23.
std::string Coarse(const char *text) {
    std::string out;
    int depth = 0;
    const char *p = text;
    const auto space = [](char c) { return c == ' ' || c == '\n'; };
    const auto word = [](char c) { return isalnum(c) || c == '_' || c == '.'; };
    while (*p) {
        if (p[0] == '/' && p[1] == '/') {
            while (*p && *p != '\n')
                ++p;
        } else if (*p == '/' && p[1] != '=') {
            const char *q = ++p;
            while (space(*q))
                ++q;
            p = q;
            while (word(*q))
                ++q;
            if (*q == '(')
                do {
                    depth += (*q == '(') - (*q == ')');
                    ++q;
                } while (depth);
            out += "*rcp_(" + Coarse(std::string(p, q).c_str()) + ")";
            p = q;
        } else if (p[0] == '/' && p[1] == '=') {
            const char *q = p += 2;
            while (*q != ';')
                ++q;
            out += "*=rcp_(" + Coarse(std::string(p, q).c_str()) + ")";
            p = q;
        } else if (!strncmp(p, "mod(", 4) && (p == text || !word(p[-1]))) {
            out += "mod_(";
            p += 4;
        } else
            out += *p++;
    }
    return out;
}
std::string CoarseShader(const char *text) {
    std::string out = "precision highp float;\n";
    char line[256];
    for (const char *type : {"float", "vec2", "vec3", "vec4"}) {
        snprintf(line, sizeof(line), "%s rcp_(%s x){return (1.+%d./8388608.)/x;}\n", type, type, MELONDS_COARSE_DIVISION);
        out += line;
        snprintf(line, sizeof(line), "%s mod_(%s x,%s y){return x-y*floor(x*rcp_(y));}\n", type, type, type);
        out += line;
        if (*type == 'v') {
            snprintf(line, sizeof(line), "%s mod_(%s x,float y){return x-y*floor(x*rcp_(y));}\n", type, type);
            out += line;
        }
    }
    // A channel that is not quite a whole number may lose one when it is stored.
    // Some bytes gain one on the Nokia 808 if only a quarter is added to them.
    out += "vec4 span_(vec4 x,float a,float b){return step(a,x)*step(x,vec4(b));}\n"
           "vec4 store_(vec4 c){vec4 x=clamp(c,0.,1.)*255.,b=floor(x);return (b+step(.25,x-b)*(span_(b,62.,62.)"
           "+span_(b,125.,127.)+span_(b,188.,190.)+span_(b,251.,254.)))/255.;}\n";
    std::string body = Coarse(text);
    const size_t main = body.find("void main(");
    body.replace(main, 10, "void main_(");
    return out + body + "\nvoid main(){main_();gl_FragColor=store_(gl_FragColor);}\n";
}
// VideoCore keeps vertices in 1/16 of a pixel and cuts off the rest towards
// the middle of the screen, so the left and upper half move to the other side.
// Its interpolation is not exact either, here by 1/64 of a texel.
std::string CoarseVertex(const char *text) {
    std::string body = text;
    body.replace(body.find("void main("), 10, "void main_(");
    const char *shift = body.find("vec2 uv;") != std::string::npos ? "uv-=.015625;" : "";
    return body + "\nvoid main(){main_();" + shift + "if(gl_Position.w>0.){vec2 g=vec2(2048.,1536.),"
                  "q=gl_Position.xy/gl_Position.w*g;gl_Position.xy=sign(q)*floor(abs(q))/g*gl_Position.w;}}\n";
}
#endif
GLuint Compile(const char *title, GLenum type, const char *source) {
#ifdef MELONDS_COARSE_DIVISION
    const std::string coarse = type == GL_FRAGMENT_SHADER ? CoarseShader(source) : CoarseVertex(source);
    source = coarse.c_str();
#endif
    const GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (ok)
        return shader;
    char text[256]{};
    glGetShaderInfoLog(shader, sizeof(text), nullptr, text);
    Log("%s %s: %s", title, type == GL_VERTEX_SHADER ? "vertex" : "fragment", text);
    glDeleteShader(shader);
    return 0;
}
GLuint Build(const char *title, const char *vertex, const char *fragment,
             std::initializer_list<const char *> attributes) {
    const GLuint v = Compile(title, GL_VERTEX_SHADER, vertex),
                 f = v ? Compile(title, GL_FRAGMENT_SHADER, fragment) : 0;
    GLuint program = 0;
    if (f) {
        program = glCreateProgram();
        glAttachShader(program, v);
        glAttachShader(program, f);
        GLuint at = 0;
        for (const char *name : attributes)
            glBindAttribLocation(program, at++, name);
        glLinkProgram(program);
        GLint ok = 0;
        glGetProgramiv(program, GL_LINK_STATUS, &ok);
        if (!ok) {
            char text[256]{};
            glGetProgramInfoLog(program, sizeof(text), nullptr, text);
            Log("%s link: %s", title, text);
            glDeleteProgram(program);
            program = 0;
        }
    }
    glDeleteShader(v);
    glDeleteShader(f);
    return program;
}
#ifdef MELONDS_DIAGNOSTICS
// Draws with every blend state the program meets. Returns the GL error, and
// which draw it was.
GLenum Try(GLuint program, Blending blending, unsigned &count) {
    static GLuint image = 0, depth = 0, target = 0, noise = 0;
    if (!target) {
        glGenTextures(1, &image);
        glBindTexture(GL_TEXTURE_2D, image);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 256, 192, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glGenRenderbuffers(1, &depth);
        glBindRenderbuffer(GL_RENDERBUFFER, depth);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, 256, 192);
        glBindRenderbuffer(GL_RENDERBUFFER, 0);
        glGenFramebuffers(1, &target);
        gpu_stats::Bind(target);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, image, 0);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth);
        u32 pixels[32 * 32], seed = 1;
        for (u32 &p : pixels)
            p = seed = seed * 1664525 + 1013904223;
        glGenTextures(1, &noise);
        glBindTexture(GL_TEXTURE_2D, noise);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 32, 32, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    }
    // Every sampler of a new program reads unit 0. Random texels take all the
    // branches of a shader.
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, noise);
    // Large enough for programs that take pixels as well as for the others
    static constexpr float rect[] = {0, 0, .5f, 1, 256, 0, .5f, 1, 0, 192, .5f, 1, 256, 192, .5f, 1};
    struct Mode {
        bool blend, alpha;
        GLenum source, rest, sourceAlpha, restAlpha;
    };
    static constexpr Mode opaque{false, true, GL_ONE, GL_ZERO, GL_ONE, GL_ZERO};
    static constexpr Mode associated[] = {
        {true, true, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA},
        {true, true, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE},
        {true, true, GL_SRC_ALPHA, GL_ZERO, GL_ONE, GL_ZERO}};
    static constexpr Mode layered[] = {
        {true, true, GL_ONE, GL_CONSTANT_ALPHA, GL_ONE, GL_ZERO},
        {true, false, GL_ONE, GL_CONSTANT_ALPHA, GL_ONE, GL_CONSTANT_ALPHA},
        {true, false, GL_ZERO, GL_DST_ALPHA, GL_ZERO, GL_DST_ALPHA},
        {true, true, GL_ONE_MINUS_DST_ALPHA, GL_ONE, GL_ONE, GL_ZERO}};
    static constexpr Mode weighted[] = {
        {true, true, GL_ONE, GL_SRC_ALPHA, GL_ZERO, GL_ONE},
        {true, false, GL_ONE, GL_SRC_ALPHA, GL_ONE, GL_SRC_ALPHA},
        {true, false, GL_ZERO, GL_DST_ALPHA, GL_ZERO, GL_DST_ALPHA},
        {true, true, GL_ONE_MINUS_DST_ALPHA, GL_ONE, GL_ONE, GL_ZERO}};
    gpu_stats::Bind(target);
    glViewport(0, 0, 256, 192);
    glUseProgram(program);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, rect);
    GLenum error = glGetError();
    auto draw = [&](const Mode &m) {
        if (error)
            return;
        (m.blend ? glEnable : glDisable)(GL_BLEND);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, m.alpha ? GL_TRUE : GL_FALSE);
        glBlendFuncSeparate(m.source, m.rest, m.sourceAlpha, m.restAlpha);
        ++count;
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        error = glGetError();
    };
    draw(opaque);
    if (blending == Associated)
        for (const Mode &m : associated)
            draw(m);
    if (blending == Layers)
        for (const Mode &m : layered)
            draw(m);
    if (blending == Weighted)
        for (const Mode &m : weighted)
            draw(m);
    if (error)
        return error;
    glFinish();
    glDisable(GL_BLEND);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    gpu_stats::Bind(0);
    return glGetError();
}
#endif
// Nothing may touch the context any more, not even to delete it. The kernel
// releases it along with the process.
[[noreturn]] void Stop() {
    RProcess().Kill(KErrGeneral);
    for (;;)
        User::After(1000000);
}
#ifdef MELONDS_DIAGNOSTICS
void Save(const char *name, const char *reason, const char *vertex, const char *fragment) {
    RFile file;
    if (file.Replace(fs, paths::Data(_L("badshader.txt")), EFileWrite) != KErrNone)
        return;
    char line[160];
    snprintf(line, sizeof(line), "%s\n%s\ncommit " MELONDS_COMMIT "\n", name, reason);
    for (const char *text : {static_cast<const char *>(line), "\n==== vertex ====\n", vertex,
                             "\n==== fragment ====\n", fragment})
        Append(file, text);
    file.Close();
}
#endif
} // namespace

#ifndef MELONDS_DIAGNOSTICS
unsigned Link(const char *title, const char *vertex, const char *fragment,
              std::initializer_list<const char *> attributes, Blending) {
    if (lost)
        return 0;
    const GLuint program = Build(title, vertex, fragment, attributes);
    if (!program)
        Stop();
    return program;
}
#else
Proving::Proving() { proving = true; }
Proving::~Proving() { proving = false; }
bool Fresh() {
    for (unsigned i = 0; i < shaderCount; ++i)
        if (shaders[i].state != Unknown)
            return false;
    return true;
}
unsigned Link(const char *title, const char *vertex, const char *fragment,
              std::initializer_list<const char *> attributes, Blending blending) {
    if (lost)
        return 0;
    u32 hash = 2166136261u + blending;
    for (const char *text : {vertex, fragment})
        for (const char *p = text; *p; ++p)
            hash = (hash ^ u8(*p)) * 16777619u;
    char name[40];
    snprintf(name, sizeof(name), "%.28s.%08x", title, unsigned(hash));
    Shader *entry = Find(name);
    if (!entry) {
        Log("no room for shader %s", name);
        Stop();
    }
    if (entry->state == Failed) {
        Log("shader %s failed in an earlier run. Delete gpu.txt to try it again", name);
        if (entry->hung) // else the file is from that run
            Save(name, "did not return in an earlier run", vertex, fragment);
        Stop();
    }
    if (proving && entry->state == Good)
        return 0;
    const bool trial = entry->state != Good;
    if (trial)
        Record("begin", name);
    const u32 t = profile::Clock();
    GLuint program = Build(title, vertex, fragment, attributes);
    unsigned mode = 0;
    const GLenum error = !program ? glGetError() : trial ? Try(program, blending, mode) : GL_NO_ERROR;
    if (!program || error) {
        char reason[80];
        if (program)
            snprintf(reason, sizeof(reason), "GL error %x at draw %u, blending %u", error, mode, unsigned(blending));
        else
            snprintf(reason, sizeof(reason), "refused, GL error %x, the messages are in log.txt", error);
        Record("failed", name);
        Log("shader %s: %s", name, reason);
        Save(name, reason, vertex, fragment);
        Stop();
    }
    if (!trial)
        return program;
    entry->state = Good;
    Record("good", name);
    Log("shader %s good, %u us", name, unsigned(profile::Clock() - t));
    if (!proving)
        return program;
    glUseProgram(0);
    glDeleteProgram(program);
    return 0;
}

[[gnu::noinline, gnu::target("arm")]] static void Spin(u32 n) {
    asm volatile("1: subs %0,%0,#1\n bne 1b" : "+r"(n) : : "cc");
}
void Describe() {
    auto text = [](GLenum name) {
        const auto *s = reinterpret_cast<const char *>(glGetString(name));
        return s ? s : "?";
    };
    Log("GL %s | %s | %s", text(GL_VENDOR), text(GL_RENDERER), text(GL_VERSION));
    const char *extensions = text(GL_EXTENSIONS);
    for (size_t i = 0, n = strlen(extensions); i < n; i += 300)
        Log("GL ext %.300s", extensions + i);
    constexpr struct {
        GLenum name;
        const char *label;
    } limits[] = {{GL_MAX_VERTEX_UNIFORM_VECTORS, "vertex vectors"},
                  {GL_MAX_FRAGMENT_UNIFORM_VECTORS, "fragment vectors"},
                  {GL_MAX_VARYING_VECTORS, "varyings"},
                  {GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS, "vertex textures"},
                  {GL_MAX_TEXTURE_IMAGE_UNITS, "textures"},
                  {GL_MAX_TEXTURE_SIZE, "texture size"}};
    for (const auto &l : limits) {
        GLint value = -1;
        glGetIntegerv(l.name, &value);
        Log("GL %s %d", l.label, int(value));
    }
    glGetError();

    // Two cycles per iteration on ARM11 once the branch is folded.
    constexpr u32 Bytes = 2 * 1024 * 1024;
    std::unique_ptr<u32[]> block(new (std::nothrow) u32[Bytes / 4]);
    if (!block)
        return;
    memset(block.get(), 0, Bytes);
    u32 t = profile::Clock();
    Spin(4000000);
    const u32 spin = profile::Clock() - t;
    // One load per cache line, each address taken from the last value.
    volatile u32 sink = 0;
    u32 at = 0;
    t = profile::Clock();
    for (u32 i = 0; i < 32768; ++i)
        at = (at + 40503 * 8 + block[at]) & (Bytes / 4 - 1);
    const u32 latency = profile::Clock() - t;
    sink = at;
    t = profile::Clock();
    memcpy(block.get(), block.get() + Bytes / 8, Bytes / 2);
    const u32 copy = profile::Clock() - t;
    t = profile::Clock();
    for (u32 i = 0; i < 64; ++i)
        User::IMB_Range(block.get(), block.get() + 64);
    const u32 barrier = profile::Clock() - t;
    Log("CPU us: 4M loops %u, 32K random loads %u, 1 MiB copy %u, 64 IMB %u", spin, latency, copy,
        barrier);

    GLuint texture = 0;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 256, 192, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glFinish();
    t = profile::Clock();
    for (int i = 0; i < 8; ++i)
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 192, GL_RGBA, GL_UNSIGNED_BYTE, block.get());
    glFinish();
    const u32 upload = profile::Clock() - t;
    t = profile::Clock();
    for (int i = 0; i < 64; ++i)
        glGetError();
    const u32 query = profile::Clock() - t;
    glDeleteTextures(1, &texture);
    Log("GL us: 8 screen uploads %u, 64 glGetError %u", upload, query);
}
#endif
} // namespace belle::guard
