// SPDX-License-Identifier: GPL-3.0-or-later
// Finds what the GLES driver of the phone accepts. The driver may link a
// program, report GL_OUT_OF_MEMORY at its first draw and then take the whole
// phone down. So every test is written to disk before it starts, the error is
// read directly after the first draw, and after an error the process is
// replaced without another GL call. The report doubles as the journal: a new
// process repeats the decisions with the results that are already known.
#include "paths.h"
#include "shaders.inc"
#include <GLES2/gl2.h>
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <e32debug.h>
#include <e32std.h>
#include <f32file.h>
#include <hal.h>
#include <map>
#include <memory>
#include <string>
#include "symbian/api/display/gles_window_context.h"
#include "symbian/api/display/window_surface.h"

namespace {
using namespace symbian::api;
using Kind = display::WindowInputKind;
constexpr int Width = 256, Height = 192, MaxHangs = 4;
constexpr unsigned Patience = 25; // seconds until the watchdog acts

RFs fs;
RFile report;
TFileName reportName;
enum Result { Good, Refused, Broken, Hung }; // Refused: does not compile or link
std::map<std::string, Result> known;
std::string trying; // begun by an earlier process that never came back
int hangs, done;
volatile unsigned beat, busy;
std::unique_ptr<display::WindowSurface> window;
std::unique_ptr<display::GlesWindowContext> context;
int screenW, screenH;
GLuint noise, target, frame;
int built; // programs of this process

unsigned Now() {
    TTime t;
    t.UniversalTime();
    return unsigned(t.Int64());
}
void Append(RFile &file, const char *text) {
    TInt end = 0;
    file.Seek(ESeekEnd, end);
    file.Write(TPtrC8(reinterpret_cast<const TUint8 *>(text), TInt(strlen(text))));
    file.Flush();
}
void Log(const char *format, ...) {
    char line[700];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof(line) - 2, format, args);
    va_end(args);
    RDebug::Printf("gpuprobe %.200s", line);
    strcat(line, "\n");
    Append(report, line);
}

// The new process waits until this one and its GL context are gone.
void Restart() {
    TBuf<32> command;
    command.Format(_L("after:%u"), unsigned(RProcess().Id().Id()));
    RProcess next;
    if (!next.Create(RProcess().FileName(), command)) {
        next.Resume();
        next.Close();
    }
    RProcess().Kill(0);
}
void AwaitPredecessor() {
    TBuf<64> command;
    if (User::CommandLineLength() > 60) return;
    User::CommandLine(command);
    TUint id = 0;
    if (command.Left(6) != _L("after:") || TLex(command.Mid(6)).Val(id, EDecimal)) return;
    RProcess last;
    if (last.Open(TProcessId(id))) return;
    for (int i = 0; i < 80 && last.ExitType() == EExitPending; ++i) User::After(100000);
    last.Close();
    User::After(500000);
}
// Tells a GL call that never returns from a phone that is dead: only in the
// first case does this line reach the disk.
TInt Watch(TAny *) {
    RFs files;
    if (files.Connect()) return 0;
    unsigned last = 0, seconds = 0;
    for (;;) {
        User::After(1000000);
        if (!busy || beat != last) {
            last = beat;
            seconds = 0;
            continue;
        }
        if (++seconds != 5 && seconds != Patience) continue;
        RFile out;
        if (!out.Open(files, reportName, EFileWrite | EFileShareAny)) {
            char line[64];
            snprintf(line, sizeof(line), "# no answer for %u s, the system still runs\n", seconds);
            Append(out, line);
            out.Close();
        }
        if (seconds == Patience) Restart();
    }
}

void ReadReport() {
    TInt size = 0;
    report.Size(size);
    std::string text(size, 0);
    TPtr8 to(reinterpret_cast<TUint8 *>(text.data()), size);
    if (size && report.Read(0, to)) return;
    std::size_t at = 0;
    while (at < text.size()) {
        auto end = text.find('\n', at);
        if (end == text.npos) end = text.size();
        const std::string line = text.substr(at, end - at);
        at = end + 1;
        const auto space = line.find(' ');
        if (space == line.npos) continue;
        const std::string verb = line.substr(0, space);
        const std::string name = line.substr(space + 1, line.find(' ', space + 1) - space - 1);
        if (verb == "try")
            trying = name;
        else if (verb == "good" || verb == "refused" || verb == "broken" || verb == "hung") {
            known[name] = verb == "good" ? Good : verb == "refused" ? Refused : verb == "broken" ? Broken : Hung;
            hangs += verb == "hung";
            if (name == trying) trying.clear();
        }
    }
}

// Progress in seven segments, drawn with nothing but clears
void Box(int x, int y, int w, int h) {
    glScissor(x, screenH - y - h, w, h);
    glClear(GL_COLOR_BUFFER_BIT);
}
void Show(bool finished) {
    for (auto e = window->PollInput(); e.ok() && *e; e = window->PollInput()) {}
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glClearColor(0, finished ? .45f : 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_SCISSOR_TEST);
    glClearColor(1, 1, 1, 1);
    static constexpr unsigned char digits[] = {0x77, 0x24, 0x5d, 0x6d, 0x2e, 0x6b, 0x7b, 0x25, 0x7f, 0x6f};
    char text[8];
    snprintf(text, sizeof(text), "%d", done);
    int x = screenW / 2 - int(strlen(text)) * 40;
    const int y = screenH / 2 - 60;
    for (const char *p = text; *p; ++p, x += 80) {
        const unsigned s = digits[*p - '0'];
        if (s & 1) Box(x, y, 60, 8);
        if (s & 2) Box(x, y, 8, 60);
        if (s & 4) Box(x + 52, y, 8, 60);
        if (s & 8) Box(x, y + 56, 60, 8);
        if (s & 16) Box(x, y + 60, 8, 60);
        if (s & 32) Box(x + 52, y + 60, 8, 60);
        if (s & 64) Box(x, y + 112, 60, 8);
    }
    glDisable(GL_SCISSOR_TEST);
    (void)context->Swap();
}

GLuint Compile(GLenum type, const std::string &source, std::string &log) {
    const GLuint s = glCreateShader(type);
    const char *text = source.c_str();
    glShaderSource(s, 1, &text, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (ok) return s;
    char info[400]{};
    glGetShaderInfoLog(s, sizeof(info) - 1, nullptr, info);
    log += type == GL_VERTEX_SHADER ? "vertex: " : "fragment: ";
    log += info;
    glDeleteShader(s);
    return 0;
}
std::string OneLine(std::string s) {
    for (char &c : s)
        if (c == '\n' || c == '\r') c = '|';
    return s.substr(0, 420);
}
void Quad(GLuint program) {
    static constexpr float quad[] = {-1, -1, 0, 0, 1, -1, 1, 0, -1, 1, 0, 1, 1, 1, 1, 1};
    GLint count = 0;
    glGetProgramiv(program, GL_ACTIVE_ATTRIBUTES, &count);
    for (int i = 0; i < 8; ++i)
        if (i < count) {
            glEnableVertexAttribArray(i);
            glVertexAttribPointer(i, 4, GL_FLOAT, GL_FALSE, 0, quad);
        } else
            glDisableVertexAttribArray(i);
}
// Values which make the shaders of the port take their long paths
void Uniforms(GLuint program) {
    GLint count = 0;
    glGetProgramiv(program, GL_ACTIVE_UNIFORMS, &count);
    int unit = 0;
    for (int i = 0; i < count; ++i) {
        char name[64]{};
        GLint size = 0;
        GLenum type = 0;
        glGetActiveUniform(program, i, sizeof(name) - 1, nullptr, &size, &type, name);
        const GLint at = glGetUniformLocation(program, name);
        if (at < 0) continue;
        if (char *p = strchr(name, '[')) *p = 0;
        if (type == GL_SAMPLER_2D) {
            glActiveTexture(GL_TEXTURE0 + unit);
            glBindTexture(GL_TEXTURE_2D, noise);
            glUniform1i(at, unit++);
        } else if (type == GL_FLOAT || type == GL_FLOAT_VEC2 || type == GL_FLOAT_VEC3) {
            const float v[] = {!strcmp(name, "pitch") ? 1.f / 256 : 1, 1, 1, 1},
                        size512[] = {512, 256, 1, 1};
            const float *from = !strcmp(name, "bounds") || !strcmp(name, "range") ? size512 : v;
            if (type == GL_FLOAT) glUniform1fv(at, 1, from);
            if (type == GL_FLOAT_VEC2) glUniform2fv(at, 1, from);
            if (type == GL_FLOAT_VEC3) glUniform3fv(at, 1, from);
        } else if (type == GL_FLOAT_VEC4 && (!strcmp(name, "map") || !strcmp(name, "gate") || !strcmp(name, "extra"))) {
            const float map[] = {1, 128, .5f, .5f}, gate[] = {16, 1, 31, 0}, extra[] = {16, 1, 1, 0};
            glUniform4fv(at, 1, *name == 'm' ? map : *name == 'g' ? gate : extra);
        } else if (type == GL_FLOAT_VEC4) {
            static float v[128 * 4];
            for (int k = 0; k < 128 * 4; ++k) v[k] = .371f + .0137f * (k % 37);
            if (!strcmp(name, "ctrl")) {
                const float c[] = {1.f / 256, 0, 0, 1};
                memcpy(v, c, sizeof(c));
            } else if (!strcmp(name, "base"))
                for (int k = 0; k < 4; ++k) {
                    const float c[] = {float(16 * k), float(128 + 8 * k), k < 2 ? 1.f : 3.f, k < 2 ? 0.f : 256.f};
                    memcpy(v + 4 * k, c, sizeof(c));
                }
            else if (!strcmp(name, "scroll"))
                for (int k = 0; k < 4; ++k) {
                    const float c[] = {k < 2 ? 3.f : 1.f, 5, float(1 << k), float(9 + 8 * k)};
                    memcpy(v + 4 * k, c, sizeof(c));
                }
            else if (!strcmp(name, "affine"))
                for (int k = 0; k < 2; ++k) {
                    const float c[] = {2, 3, 1, 0};
                    memcpy(v + 4 * k, c, sizeof(c));
                }
            else if (!strcmp(name, "stepY")) {
                const float c[] = {0, 1, 0, 1};
                memcpy(v, c, sizeof(c));
            }
            glUniform4fv(at, std::min(size, 128), v);
        }
    }
    glActiveTexture(GL_TEXTURE0);
}
// Every line is on disk before the step it announces.
bool Begin(const std::string &name) {
    if (hangs >= MaxHangs) return false;
    Show(false);
    User::ResetInactivityTime();
    Log("try %s", name.c_str());
    busy = 1;
    ++beat;
    return true;
}
Result End(const std::string &name, Result result, const char *format, ...) {
    char text[600];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    busy = 0;
    ++beat;
    ++done;
    static constexpr const char *verbs[] = {"good", "refused", "broken", "hung"};
    Log("%s %s %s", verbs[result], name.c_str(), text);
    known[name] = result;
    if (result == Broken) {
        report.Close();
        Restart();
    }
    return result;
}
Result Test(const std::string &name, const std::string &vs, const std::string &fs) {
    if (const auto at = known.find(name); at != known.end()) {
        ++done;
        return at->second;
    }
    if (!Begin(name)) return Hung;
    const unsigned t0 = Now();
    std::string log;
    const GLuint v = Compile(GL_VERTEX_SHADER, vs, log), f = Compile(GL_FRAGMENT_SHADER, fs, log);
    if (!v || !f) return End(name, Refused, "compile %s", OneLine(log).c_str());
    const GLuint program = glCreateProgram();
    glAttachShader(program, v);
    glAttachShader(program, f);
    glDeleteShader(v);
    glDeleteShader(f);
    glLinkProgram(program);
    GLint linked = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!linked) {
        char info[400]{};
        glGetProgramInfoLog(program, sizeof(info) - 1, nullptr, info);
        glDeleteProgram(program);
        glGetError();
        return End(name, Refused, "link %s", OneLine(info).c_str());
    }
    const unsigned t1 = Now();
    glUseProgram(program);
    Uniforms(program);
    Quad(program);
    glBindFramebuffer(GL_FRAMEBUFFER, frame);
    glViewport(0, 0, Width, Height);
    if (const GLenum error = glGetError()) return End(name, Broken, "setup error %x", error);
#ifdef PROBE_SIMULATE
    if (name == "branch-16") return End(name, Broken, "simulated");
    if (name == "nest-8")
        for (;;) User::After(1000);
#endif
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    if (const GLenum error = glGetError()) return End(name, Broken, "draw error %x", error);
    glFinish();
    if (const GLenum error = glGetError()) return End(name, Broken, "finish error %x", error);
    const unsigned t2 = Now();
    for (int i = 0; i < 8; ++i) glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glFinish();
    const unsigned t3 = Now();
    unsigned char p[4]{};
    glReadPixels(77, 55, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, p);
    if (const GLenum error = glGetError()) return End(name, Broken, "late error %x", error);
    glUseProgram(0);
    glDeleteProgram(program);
    return End(name, Good, "build=%u first=%u draw=%u px=%02x%02x%02x%02x", t1 - t0, t2 - t1, (t3 - t2) / 8, p[0],
               p[1], p[2], p[3]);
}

// The shaders of the port with the blend states they are used with. VideoCore
// blends at the end of the fragment shader, so each state is another program
// for the driver. Every state has a test of its own.
struct Blend {
    bool alpha; // written
    GLenum source, rest, sourceAlpha, restAlpha;
};
constexpr Blend blends[3][4] = {
    {{true, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA},
     {true, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE},
     {true, GL_SRC_ALPHA, GL_ZERO, GL_ONE, GL_ZERO},
     {true, GL_SRC_ALPHA, GL_ZERO, GL_ONE, GL_ZERO}},
    {{true, GL_ONE, GL_CONSTANT_ALPHA, GL_ONE, GL_ZERO},
     {false, GL_ONE, GL_CONSTANT_ALPHA, GL_ONE, GL_CONSTANT_ALPHA},
     {false, GL_ZERO, GL_DST_ALPHA, GL_ZERO, GL_DST_ALPHA},
     {true, GL_ONE_MINUS_DST_ALPHA, GL_ONE, GL_ONE, GL_ZERO}},
    {{true, GL_ONE, GL_SRC_ALPHA, GL_ZERO, GL_ONE},
     {false, GL_ONE, GL_SRC_ALPHA, GL_ONE, GL_SRC_ALPHA},
     {false, GL_ZERO, GL_DST_ALPHA, GL_ZERO, GL_DST_ALPHA},
     {true, GL_ONE_MINUS_DST_ALPHA, GL_ONE, GL_ONE, GL_ZERO}}};
void SetBlend(const Blend *b) {
    (b ? glEnable : glDisable)(GL_BLEND);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, !b || b->alpha);
    if (b) glBlendFuncSeparate(b->source, b->rest, b->sourceAlpha, b->restAlpha);
}
// A process without programs, so that no test inherits from the ones before
void Fresh() {
    if (!built) return;
    report.Close();
    Restart();
}
std::string State(const Real &r, int state) {
    return std::string(r.name) + (state ? "/blend" + std::to_string(state) : "/opaque");
}
int States(const Real &r) { return r.blending ? 5 : 1; }
GLuint Build(const Real &r, std::string &log) {
    const GLuint v = Compile(GL_VERTEX_SHADER, r.vs, log), f = v ? Compile(GL_FRAGMENT_SHADER, r.fs, log) : 0;
    if (!f) return 0;
    const GLuint program = glCreateProgram();
    glAttachShader(program, v);
    glAttachShader(program, f);
    glDeleteShader(v);
    glDeleteShader(f);
    glLinkProgram(program);
    ++built;
    GLint linked = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (linked) return program;
    char info[400]{};
    glGetProgramInfoLog(program, sizeof(info) - 1, nullptr, info);
    log += info;
    glDeleteProgram(program);
    return 0;
}
void Ready(GLuint program) {
    glBindFramebuffer(GL_FRAMEBUFFER, frame);
    glViewport(0, 0, Width, Height);
    glUseProgram(program);
    Uniforms(program);
    Quad(program);
}
void One(const Real &r) {
    int missing = 0;
    for (int i = 0; i < States(r); ++i) missing += !known.count(State(r, i));
    if (!missing || hangs >= MaxHangs) return;
    // One that failed or hung is not drawn again.
    for (int i = 0; i < States(r); ++i)
        if (const auto k = known.find(State(r, i)); k != known.end() && k->second != Good) return;
    if (built >= 6) Fresh();
    const std::string title = std::string(r.name) + "/build";
    if (known.count(title) && known[title] != Good) return;
    if (!Begin(title)) return;
    const unsigned t0 = Now();
    std::string log;
    const GLuint program = Build(r, log);
    if (!program) {
        End(title, Refused, "%s", OneLine(log).c_str());
        return;
    }
    Ready(program);
    if (const GLenum error = glGetError()) End(title, Broken, "setup error %x", error);
    End(title, Good, "us=%u", Now() - t0);
    for (int i = 0; i < States(r); ++i) {
        const std::string name = State(r, i);
        if (known.count(name)) continue;
        if (!Begin(name)) return;
        Ready(program); // Begin has shown the progress
        SetBlend(i ? &blends[r.blending - 1][i - 1] : nullptr);
        glBlendColor(0, 0, 0, .5f);
        const unsigned t1 = Now();
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        if (const GLenum error = glGetError()) End(name, Broken, "draw error %x", error);
        Log("# drawn");
        glFinish();
        if (const GLenum error = glGetError()) End(name, Broken, "finish error %x", error);
        const unsigned t2 = Now();
        for (int k = 0; k < 8; ++k) glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glFinish();
        const unsigned t3 = Now();
        SetBlend(nullptr);
        if (const GLenum error = glGetError()) End(name, Broken, "late error %x", error);
        End(name, Good, "first=%u draw=%u", t2 - t1, (t3 - t2) / 8);
    }
    glUseProgram(0);
    glDeleteProgram(program);
}
// Everything in one process, with a line before each step. "keep" leaves the
// programs alive as a game does. "loop" repeats what rel8 did: unset uniforms, and
// the target itself as the texture.
void Pile(const char *name, bool keep, bool loop) {
    if (known.count(name) || hangs >= MaxHangs) return;
    Fresh();
    if (!Begin(name)) return;
    int draws = 0;
    for (const Real &r : reals) {
        bool good = true;
        for (int i = 0; i < States(r); ++i) {
            const auto k = known.find(State(r, i));
            good &= k != known.end() && k->second == Good;
        }
        if (!good) continue;
        Log("# %s %s", name, r.name);
        std::string log;
        const GLuint program = Build(r, log);
        if (!program) {
            End(name, Broken, "%s does not build, error %x", r.name, glGetError());
            return;
        }
        if (loop) {
            glBindFramebuffer(GL_FRAMEBUFFER, frame);
            glViewport(0, 0, Width, Height);
            glUseProgram(program);
            Quad(program);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, target);
        } else
            Ready(program);
        for (int i = 0; i < States(r); ++i) {
            SetBlend(i ? &blends[r.blending - 1][i - 1] : nullptr);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            ++draws;
            if (const GLenum error = glGetError()) End(name, Broken, "%s state %d draw %d error %x", r.name, i, draws, error);
        }
        Log("# drawn");
        glFinish();
        if (const GLenum error = glGetError()) End(name, Broken, "%s draw %d finish error %x", r.name, draws, error);
        ++beat;
        SetBlend(nullptr);
        glUseProgram(0);
        if (!keep) glDeleteProgram(program);
    }
    End(name, Good, "programs=%d draws=%d", built, draws);
}

// Climbs until something fails, then narrows the limit down.
template <class Make> void Series(const char *family, std::initializer_list<int> steps, Make &&make) {
    auto run = [&](int n) {
        const auto source = make(n);
        return Test(std::string(family) + "-" + std::to_string(n), source.first, source.second);
    };
    int low = 0, high = 0;
    Result result = Good;
    for (int n : steps) {
        result = run(n);
        if (result != Good) {
            high = n;
            break;
        }
        low = n;
    }
    for (int k = 0; high && low && result != Hung && k < 4 && high - low > std::max(1, low / 16); ++k) {
        const int n = (low + high) / 2;
        result = run(n);
        (result == Good ? low : high) = n;
    }
    if (hangs < MaxHangs && !known.count(std::string("limit-") + family)) {
        Log("good limit-%s last=%d fail=%d", family, low, high);
        known[std::string("limit-") + family] = Good;
    }
}

using Pair = std::pair<std::string, std::string>;
const std::string flat = "attribute vec4 a;varying vec2 uv;void main(){uv=a.zw;gl_Position=vec4(a.xy,0.,1.);}";
const std::string head = "precision highp float;varying vec2 uv;uniform sampler2D t;uniform vec4 u;\n";
std::string S(int n) { return std::to_string(n); }
std::string F(double x) {
    char s[24];
    snprintf(s, sizeof(s), "%.5f", x);
    return s;
}
template <class Each> std::string Repeat(int n, Each &&each) {
    std::string s;
    for (int i = 0; i < n; ++i) s += each(i);
    return s;
}
std::string Main(const std::string &body) { return "void main(){vec4 a=u+uv.xyxy;\n" + body + "gl_FragColor=a;}"; }
// The vertex tests carry their result to the picture
const std::string shade = "precision highp float;varying vec4 c;void main(){gl_FragColor=c;}";
std::string Vertex(const std::string &globals, const std::string &body) {
    return "attribute vec4 a;varying vec4 c;uniform vec4 u;\n" + globals + "void main(){c=u+a;\n" + body +
           "gl_Position=vec4(a.xy,0.,1.);}";
}
std::string Live(int n, const char *result, const char *seed) {
    std::string s = Repeat(n, [&](int i) {
        return "vec4 v" + S(i) + "=fract(" + seed + "*" + F(1.37 + i * .731) + "+u." + (i & 1 ? "wzyx" : "yxwz") + ");\n";
    });
    // Both directions, so that all of them have to stay
    for (int pass = 0; pass < 2; ++pass)
        s += Repeat(n, [&](int i) {
            return std::string(result) + "=fract(" + result + "*v" + S(pass ? n - 1 - i : i) + ".yzwx+v" + S(i) + ");\n";
        });
    return s;
}

void Shaders() {
    const auto alu = {16, 32, 64, 128, 192, 256, 384, 512, 768, 1024};
    Series("alu", alu, [](int n) {
        return Pair(flat, head + Main(Repeat(n, [](int) { return std::string("a=fract(a.yzwx*u+a);\n"); })));
    });
    Series("live", {2, 4, 6, 8, 10, 12, 14, 16, 20, 24, 32}, [](int n) { return Pair(flat, head + Main(Live(n, "a", "a"))); });
    Series("tex", {1, 2, 4, 8, 12, 16, 24, 32, 48, 64}, [](int n) {
        return Pair(flat, head + Main(Repeat(n, [](int i) { return "a+=texture2D(t,uv+vec2(" + F(i * .013) + "," + F(i * .007) + "));\n"; }) + "a=fract(a);"));
    });
    Series("chain", {1, 2, 3, 4, 6, 8, 12, 16, 24, 32}, [](int n) {
        return Pair(flat, head + Main(Repeat(n, [](int i) { return "a=texture2D(t,fract(a.xy+a.zw*" + F(i * .1 + .1) + "));\n"; })));
    });
    Series("branch", {2, 4, 8, 16, 32, 64, 96}, [](int n) {
        return Pair(flat, head + Main(Repeat(n, [](int i) { return "if(fract(a.x*" + F(i + 1.3) + ")>.5){a=fract(a.wxyz*u+" + F(i * .1) + ");}else a.y=fract(a.y+a.z);\n"; })));
    });
    Series("branchtex", {1, 2, 4, 8, 12, 16, 24, 32}, [](int n) {
        return Pair(flat, head + Main(Repeat(n, [](int i) { return "if(fract(a.x*" + F(i + 1.3) + ")>.5)a=texture2D(t,a.yz);\n"; })));
    });
    Series("nest", {2, 4, 6, 8, 12, 16}, [](int n) {
        return Pair(flat, head + Main(Repeat(n, [](int i) { return "a=fract(a*1.7+.1);if(a.x>" + F(.1 + i * .01) + "){\n"; }) + "a=texture2D(t,a.xy);" + std::string(n, '}')));
    });
    Series("consts", {16, 32, 64, 96, 128, 192, 256, 384}, [](int n) {
        return Pair(flat, head + Main(Repeat(n, [](int i) { return "a.x=fract(a.x*" + F(1.0317 + i * .0173) + "+a.y);\n"; })));
    });
    Series("uniforms", {16, 32, 64, 96, 112, 120, 126}, [](int n) {
        return Pair(flat, head + "uniform vec4 w[" + S(n) + "];\n" + Main(Repeat(n, [](int i) { return "a+=w[" + S(i) + "];\n"; }) + "a=fract(a);"));
    });
    Series("samplers", {1, 2, 4, 6, 7, 8}, [](int n) {
        return Pair(flat, "precision highp float;varying vec2 uv;uniform vec4 u;\n" + Repeat(n, [](int i) { return "uniform sampler2D t" + S(i) + ";\n"; }) +
                              Main(Repeat(n, [](int i) { return "a+=texture2D(t" + S(i) + ",uv*" + F(1 + i * .1) + ");\n"; }) + "a=fract(a);"));
    });
    Series("varyings", {1, 2, 4, 6, 7, 8}, [](int n) {
        const std::string all = Repeat(n, [](int i) { return "varying vec4 y" + S(i) + ";\n"; });
        return Pair("attribute vec4 a;\n" + all + "void main(){" + Repeat(n, [](int i) { return "y" + S(i) + "=a*" + F(i + .5) + ";\n"; }) + "gl_Position=vec4(a.xy,0.,1.);}",
                    "precision highp float;\n" + all + "void main(){vec4 a=vec4(0.);" + Repeat(n, [](int i) { return "a+=y" + S(i) + ";\n"; }) + "gl_FragColor=fract(a);}");
    });
    Series("findex", {1, 2, 4, 8, 12, 16}, [](int n) {
        return Pair(flat, head + "uniform vec4 w[32];\n" + Main(Repeat(n, [](int i) { return "a+=w[int(mod(gl_FragCoord.x+" + S(i) + ".,32.))];\n"; }) + "a=fract(a);"));
    });
    Series("valu", alu, [](int n) { return Pair(Vertex("", Repeat(n, [](int) { return std::string("c=fract(c.yzwx*u+c);\n"); })), shade); });
    Series("vlive", {2, 4, 6, 8, 10, 12, 14, 16, 20, 24, 32}, [](int n) { return Pair(Vertex("", Live(n, "c", "a")), shade); });
    Series("vbranch", {2, 4, 8, 16, 32, 64}, [](int n) {
        return Pair(Vertex("", Repeat(n, [](int i) { return "if(fract(c.x*" + F(i + 1.3) + ")>.5)c=fract(c.wxyz*u+" + F(i * .1) + ");\n"; })), shade);
    });
    Series("vdiv", {4, 8, 16, 32, 64, 128}, [](int n) {
        return Pair(Vertex("", Repeat(n, [](int i) { return "c.x=floor(c.y*99./(c.x+" + F(i + 1.1) + "))+c.z;\n"; }) + "c=fract(c);"), shade);
    });
    Series("vindex", {4, 8, 12, 14, 15, 16, 20}, [](int n) {
        return Pair(Vertex("uniform vec4 w[96];\n", "int k=int(a.z*7.);\n" + Repeat(n, [](int i) { return "c+=w[k+" + S(i) + "];\n"; }) + "c=fract(c);"), shade);
    });
    Series("varray", {64, 96, 112, 120, 124, 126, 127}, [](int n) {
        return Pair(Vertex("uniform vec4 w[" + S(n) + "];\n", "int k=int(a.z*7.)*8;\n" + Repeat(8, [](int i) { return "c+=w[k+" + S(i) + "];\n"; }) + "c=fract(c);"), shade);
    });
}

// Microseconds per operation, including the wait for the GPU
template <class Op> void Cost(const char *what, int repeat, Op &&op) {
    const std::string name = std::string("cost-") + what;
    if (known.count(name)) {
        ++done;
        return;
    }
    if (!Begin(name)) return;
    glBindFramebuffer(GL_FRAMEBUFFER, frame);
    glViewport(0, 0, Width, Height);
    op(0);
    if (const GLenum error = glGetError()) {
        End(name, Broken, "error %x", error);
        return;
    }
    glFinish();
    const unsigned t0 = Now();
    for (int i = 0; i < repeat; ++i) op(i);
    const unsigned t1 = Now();
    glFinish();
    const unsigned t2 = Now();
    if (const GLenum error = glGetError())
        End(name, Broken, "late error %x", error);
    else
        End(name, Good, "submit=%u total=%u", (t1 - t0) / repeat, (t2 - t0) / repeat);
}
GLuint Simple(const std::string &vs, const std::string &fs) {
    std::string log;
    const GLuint program = glCreateProgram();
    glAttachShader(program, Compile(GL_VERTEX_SHADER, vs, log));
    glAttachShader(program, Compile(GL_FRAGMENT_SHADER, fs, log));
    glBindAttribLocation(program, 0, "a");
    glLinkProgram(program);
    glUseProgram(program);
    Uniforms(program);
    return program;
}
void Costs() {
    const GLuint a = Simple(flat, head + "void main(){gl_FragColor=texture2D(t,uv)+u;}");
    const GLuint many = Simple("attribute vec4 a;uniform vec4 w[120];varying vec2 uv;void main(){uv=a.zw;gl_Position=vec4(a.xy*.02,0.,1.)+w[int(a.x+1.)]*.001;}",
                               head + "void main(){gl_FragColor=texture2D(t,uv)+u;}");
    std::unique_ptr<unsigned char[]> data(new unsigned char[Width * 256 * 4]);
    for (int i = 0; i < Width * 256 * 4; ++i) data[i] = i * 31 >> 3;
    static float list[3072 * 4], numbers[480];
    for (int i = 0; i < 3072 * 4; ++i) list[i] = (i * 7919 % 1000) * .001f - .5f;
    Quad(a);
    glUseProgram(a);
    const GLint color = glGetUniformLocation(a, "u"), records = glGetUniformLocation(many, "w[0]");
    auto draw = [] { glDrawArrays(GL_TRIANGLE_STRIP, 0, 4); };
    GLuint spare = 0, second = 0, buffer = 0;
    glGenTextures(1, &spare);
    glBindTexture(GL_TEXTURE_2D, spare);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, Width, 256, 0, GL_RGBA, GL_UNSIGNED_BYTE, data.get());
    glGenFramebuffers(1, &second);
    glBindFramebuffer(GL_FRAMEBUFFER, second);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, spare, 0);
    glBindTexture(GL_TEXTURE_2D, noise);
    Cost("error", 64, [](int) { glGetError(); });
    Cost("clear", 32, [](int) { glClear(GL_COLOR_BUFFER_BIT); });
    Cost("fill", 32, [&](int) { draw(); });
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_SRC_ALPHA);
    Cost("fill-blend", 32, [&](int) { draw(); });
    glDisable(GL_BLEND);
    Cost("draw-small", 256, [&](int) {
        glViewport(0, 0, 4, 4);
        draw();
    });
    Cost("draw-uniform", 256, [&](int i) {
        glViewport(0, 0, 4, 4);
        glUniform4f(color, i * .001f, 0, 0, 0);
        draw();
    });
    Cost("draw-program", 128, [&](int i) {
        glViewport(0, 0, 4, 4);
        glUseProgram(i & 1 ? many : a);
        draw();
    });
    glUseProgram(many);
    Cost("draw-120-vectors", 64, [&](int i) {
        numbers[0] = i;
        glUniform4fv(records, 120, numbers);
        draw();
    });
    glUseProgram(a);
    Cost("switch-target", 64, [&](int i) {
        glBindFramebuffer(GL_FRAMEBUFFER, i & 1 ? second : frame);
        draw();
    });
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, list);
    Cost("client-3072-vertices", 16, [&](int) { glDrawArrays(GL_TRIANGLES, 0, 3072); });
    glGenBuffers(1, &buffer);
    glBindBuffer(GL_ARRAY_BUFFER, buffer);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, nullptr);
    Cost("buffer-3072-vertices", 16, [&](int) {
        glBufferData(GL_ARRAY_BUFFER, sizeof(list), list, GL_STREAM_DRAW);
        glDrawArrays(GL_TRIANGLES, 0, 3072);
    });
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, list);
    glBindTexture(GL_TEXTURE_2D, spare);
    auto upload = [&](int w, int h) {
        return [&, w, h](int i) {
            data[0] = i;
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, data.get());
        };
    };
    Cost("upload-256x192", 16, upload(256, 192));
    Cost("upload-128x64", 32, upload(128, 64));
    Cost("upload-256x16", 32, upload(256, 16));
    Cost("upload-128x1", 64, upload(128, 1));
    Cost("copy-256x192", 16, [&](int) { glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, 256, 192); });
    glBindTexture(GL_TEXTURE_2D, noise);
    Cost("read-256x192", 8, [&](int) { glReadPixels(0, 0, 256, 192, GL_RGBA, GL_UNSIGNED_BYTE, data.get()); });
    glDeleteBuffers(1, &buffer);
    glDeleteFramebuffers(1, &second);
    glDeleteTextures(1, &spare);
    glDeleteProgram(a);
    glDeleteProgram(many);
}
// Up to 40 MB, which the emulator may use. Not until it breaks: the memory is
// shared with the rest of the system.
void Memory() {
    const std::string name = "memory";
    if (known.count(name)) return;
    if (!Begin(name)) return;
    GLuint pages[10]{};
    std::unique_ptr<unsigned char[]> row(new unsigned char[4096]());
    for (int i = 0; i < 10; ++i) {
        glGenTextures(1, &pages[i]);
        glBindTexture(GL_TEXTURE_2D, pages[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1024, 1024, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1024, 1, GL_RGBA, GL_UNSIGNED_BYTE, row.get());
        if (const GLenum error = glGetError()) {
            End(name, Broken, "error %x after %d MB", error, i * 4);
            return;
        }
        ++beat;
    }
    glDeleteTextures(10, pages);
    End(name, Good, "40 MB");
}
void Describe() {
    if (known.count("driver")) return;
    for (GLenum name : {GL_VENDOR, GL_RENDERER, GL_VERSION, GL_SHADING_LANGUAGE_VERSION, GL_EXTENSIONS})
        Log("# %.600s", reinterpret_cast<const char *>(glGetString(name)));
    constexpr struct {
        GLenum name;
        const char *label;
    } limits[] = {{GL_MAX_VERTEX_ATTRIBS, "attributes"},
                  {GL_MAX_VERTEX_UNIFORM_VECTORS, "vertex uniforms"},
                  {GL_MAX_FRAGMENT_UNIFORM_VECTORS, "fragment uniforms"},
                  {GL_MAX_VARYING_VECTORS, "varyings"},
                  {GL_MAX_TEXTURE_IMAGE_UNITS, "textures"},
                  {GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS, "vertex textures"},
                  {GL_MAX_TEXTURE_SIZE, "texture size"}};
    for (const auto &l : limits) {
        GLint value = -1;
        glGetIntegerv(l.name, &value);
        Log("# max %s %d", l.label, int(value));
    }
    for (GLenum stage : {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER}) {
        GLint range[2]{}, bits = -1;
        glGetShaderPrecisionFormat(stage, GL_HIGH_FLOAT, range, &bits);
        Log("# highp %s range %d..%d bits %d", stage == GL_VERTEX_SHADER ? "vertex" : "fragment", int(range[0]), int(range[1]), int(bits));
    }
    glGetError();
    Log("good driver");
}
bool Setup() {
    auto w = display::WindowSurface::CreateUnique("GPU Probe");
    if (!w.ok()) return false;
    window = std::move(*w);
    auto c = display::GlesWindowContext::CreateUnique(window.get(), 2);
    if (!c.ok()) return false;
    context = std::move(*c);
    if (!context->MakeCurrent().ok()) return false;
    const auto size = context->SurfaceSize();
    if (!size.ok()) return false;
    screenW = size->width;
    screenH = size->height;
    std::unique_ptr<unsigned char[]> pixels(new unsigned char[256 * 256 * 4]);
    unsigned seed = 1;
    for (int i = 0; i < 256 * 256 * 4; ++i) pixels[i] = (seed = seed * 1103515245 + 12345) >> 16;
    glGenTextures(1, &noise);
    glGenTextures(1, &target);
    for (GLuint id : {target, noise}) {
        glBindTexture(GL_TEXTURE_2D, id);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 256, 256, 0, GL_RGBA, GL_UNSIGNED_BYTE, id == noise ? pixels.get() : nullptr);
    }
    glGenFramebuffers(1, &frame);
    glBindFramebuffer(GL_FRAMEBUFFER, frame);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
    return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE && !glGetError();
}
} // namespace

int main() {
    AwaitPredecessor();
    if (fs.Connect()) return KErrGeneral;
    belle::paths::Open(fs);
    reportName = belle::paths::Data(_L("gpuprobe2.txt"));
    const TUint mode = EFileRead | EFileWrite | EFileShareAny;
    if (report.Open(fs, reportName, mode) && report.Create(fs, reportName, mode)) return KErrGeneral;
    ReadReport();
    if (!trying.empty()) {
        Log("hung %s", trying.c_str());
        known[trying] = Hung;
        ++hangs;
    }
    if (!Setup()) {
        Log("# no GL context");
        return KErrGeneral;
    }
    RThread watchdog;
    if (!watchdog.Create(_L("watch"), Watch, 16384, nullptr, nullptr)) {
        watchdog.SetPriority(EPriorityRealTime);
        watchdog.Resume();
    }
    Describe();
#ifdef PROBE_LIMITS
    Shaders();
    Costs();
    Memory();
#endif
    for (const Real &r : reals) One(r);
    Pile("pile", false, false);
    Pile("keep", true, false);
    Pile("loop", false, true); // last, the most likely to hang
    if (!known.count("finished")) Log("good finished hangs=%d", hangs);
    Show(true);
    for (;;) {
        for (auto e = window->PollInput(); e.ok() && *e; e = window->PollInput())
            if ((*e)->kind == Kind::kPointerUp || (*e)->kind == Kind::kCloseRequested ||
                (*e)->kind == Kind::kEndKeyClose)
                RProcess().Kill(0);
        User::After(50000);
    }
}
