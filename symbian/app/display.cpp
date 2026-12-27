// SPDX-License-Identifier: GPL-3.0-or-later
#include "display.h"
#include "../video/compose.h"
#include "pad.h"
#include "layout.h"
#include "settings.h"
#include "audio.h"
#include "../video/compare.h"
#include "profile.h"
#include "../video/gpu_stats.h"
#include "../video/raster.h"
#include "../video/guard.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <e32debug.h>
#include <e32keys.h>
#include <w32std.h>
#include <GLES2/gl2.h>
namespace belle {
namespace {
using Kind = display::WindowInputKind;
// Pressed halfway and fully
constexpr struct {
    int scan;
    unsigned code;
} cameraKeys[] = {{EStdKeyApplication19, EKeyApplication19}, {EStdKeyDevice7, EKeyDevice7}};
} // namespace
GLuint CompileShader(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (ok)
        return s;
    char log[160]{};
    glGetShaderInfoLog(s, sizeof(log), nullptr, log);
    RDebug::Printf("melonDS GLSL %s", log);
    glDeleteShader(s);
    return 0;
}
namespace {
GLuint link(GLuint vs, const char *fragment) {
    GLuint fs = CompileShader(GL_FRAGMENT_SHADER, fragment), program = glCreateProgram();
    glAttachShader(program, vs);
    glAttachShader(program, fs);
    glBindAttribLocation(program, 0, "a");
    glLinkProgram(program);
    glDeleteShader(fs);
    GLint ok = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok) return 0;
    glUseProgram(program);
    glUniform1i(glGetUniformLocation(program, "image"), 0);
    return program;
}
void filter(GLint mode) {
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, mode);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, mode);
}
GLuint texture(int w, int h, const void *pixels, GLint mode) {
    GLuint t = 0;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    filter(mode);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    return t;
}
} // namespace

bool Display::Init() {
    auto w = display::WindowSurface::CreateUnique("melonDS", {.multi_touch = true});
    if (!w.ok())
        return false;
    window = std::move(*w);
    auto c = display::GlesWindowContext::CreateUnique(window.get(), 2);
    if (!c.ok())
        return false;
    context = std::move(*c);
    if (!context->MakeCurrent().ok() || !Resize())
        return false;
    // EGL may only expose an interval of one on the device.
    (void)context->SetSwapInterval(0);
    GLuint vs = CompileShader(GL_VERTEX_SHADER, "attribute vec4 a; varying vec2 uv;"
                                                "void main(){uv=a.zw;gl_Position=vec4(a.xy,0.,1.);}");
    // Channels hold the 6 bits of the DS. At 1.4 and 1.125 times the size,
    // plain nearest pixels come out uneven. The filter only blends the one
    // row or column of phone pixels where two DS pixels meet.
    game = link(vs, "#ifdef GL_FRAGMENT_PRECISION_HIGH\nprecision highp float;\n#else\n"
                    "precision mediump float;\n#endif\n"
                    "varying vec2 uv;uniform sampler2D image;uniform vec2 scale;uniform float gain;"
                    "void main(){vec2 t=uv*vec2(256.,192.),n=floor(t+.5);"
                    "t=n+clamp((t-n)*scale,-.5,.5);"
                    "gl_FragColor=vec4(texture2D(image,t/vec2(256.,192.)).rgb*gain,1.);}");
    plain = link(vs, "precision mediump float;varying vec2 uv;uniform sampler2D image;uniform float gain;"
                     "void main(){vec4 t=texture2D(image,uv);gl_FragColor=vec4(t.rgb*gain,t.a);}");
    glDeleteShader(vs);
    if (!game || !plain)
        return false;
    scale = glGetUniformLocation(game, "scale");
    gameGain = glGetUniformLocation(game, "gain");
    plainGain = glGetUniformLocation(plain, "gain");
    glEnableVertexAttribArray(0);
    for (int i = 0; i < 2; ++i) textures[i] = texture(256, 192, nullptr, GL_LINEAR);
    screens[0] = textures[0];
    screens[1] = textures[1];
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    return context->Swap().ok();
}

bool Display::Resize() {
    auto size = context->SurfaceSize();
    if (!size.ok())
        return false;
    width = size->width;
    height = size->height;
    RDebug::Printf("melonDS GLES2 %dx%d", width, height);
    glViewport(0, 0, width, height);
    landscape = width > height;
    return true;
}

void Display::Capture(bool on) {
    if (on == captured)
        return;
    captured = on;
    if (!on)
        return window->ReleaseCapturedKeys();
    for (const auto &key : cameraKeys)
        if (const auto status = window->CaptureKey(key.scan, key.code, 0x7fffffff); !status.ok())
            guard::Log("camera key not available: %.60s", std::string(status.message()).c_str());
}

void Display::ClearInput() {
    // Fingers still down stay ignored until they lift
    for (auto &f : fingers)
        if (f.kind != Contact::Up) f = {Contact::Ignored};
    first = -1;
    keys = camera = 0;
}

void Display::ResetInput() {
    ClearInput();
    stale = true;
    previous[0] = previous[1] = nullptr;
}

namespace {
// What CAknAppUi::SetOrientationL sends for programs with an Avkon interface
class LayoutServer : public RSessionBase {
  public:
    TInt Request(TInt group, Orientation orientation) {
        _LIT(Name, "101fdfae_10207218_AppServer");
        // The version is the UID of the service, 0x10207219
        TInt err = CreateSession(Name, TVersion(0x19, 0x72, 0x1020));
        if (err)
            return err;
        constexpr TInt SetSgcParams = 59;
        constexpr TUint FullScreen = 1, Specified = 4, Landscape = 8;
        // The server passes over window groups without a layout of the status
        // pane and takes the orientation from the program behind them.
        constexpr TInt EmptyStatusPane = 0x8cc0035; // R_AVKON_STATUS_PANE_LAYOUT_EMPTY
        struct Parameters {
            TInt group;
            TUint flags;
            TInt statusPane, statusPaneFlags, screenMode;
        } parameters{group, FullScreen, EmptyStatusPane, 0, -1};
        if (orientation != Orientation::Auto)
            parameters.flags |= Specified;
        if (orientation == Orientation::Landscape)
            parameters.flags |= Landscape;
        TPckg<Parameters> package(parameters);
        err = SendReceive(SetSgcParams, TIpcArgs(&package));
        Close();
        return err;
    }
};
} // namespace

void Display::Orient(Orientation orientation) {
    // First, as it takes in a new shape of the window without an event. The
    // request below has one, a change of the display.
    if (const auto status = window->SetAutomaticOrientation(orientation == Orientation::Auto); !status.ok())
        guard::Log("window does not turn: %.60s", std::string(status.message()).c_str());
    const TInt group = static_cast<RWindow *>(window->NativeWindowHandle())->WindowGroupId();
    const TInt err = LayoutServer().Request(group, orientation);
    if (err)
        guard::Log("orientation %d refused: %d", int(orientation), err);
}

bool Display::Poll(Input &input) {
    input.swap = false;
    input.buttons = 0;
    input.x = -1;
    input.touch.began = input.touch.ended = false;
    auto collect = [&](const Contact &f) {
        input.buttons |= f.buttons;
        if (f.kind == Contact::Stylus) {
            input.x = f.x;
            input.y = f.y;
        }
    };
    for (;;) {
        auto event = window->PollInput();
        if (!event.ok())
            return false;
        if (!*event)
            break;
        const auto &e = **event;
        switch (e.kind) {
        case Kind::kCloseRequested:
        case Kind::kEndKeyClose:
            return false;
        case Kind::kFocusLost:
            Capture(false);
            ClearInput();
            input.focused = input.touch.down = input.touch.began = false;
            input.buttons = 0;
            input.x = -1;
            break;
        case Kind::kFocusGained:
            Capture(true);
            previous[0] = previous[1] = nullptr;
            stale = input.focused = input.refresh = input.returned = true;
            break;
        case Kind::kDisplayChanged:
            previous[0] = previous[1] = nullptr;
            stale = input.refresh = true;
            ClearInput();
            input.touch.down = input.touch.began = false;
            if (!context->RefreshSurface().ok() || !Resize())
                return false;
            // The new window is white until the first picture, and that of a
            // game that starts takes a while
            Prepare();
            if (!context->Swap().ok())
                return false;
            break;
        case Kind::kKeyDown:
        case Kind::kKeyUp: {
            const bool down = e.kind == Kind::kKeyDown;
            // Pressed halfway and fully. The first may be released after the other.
            for (unsigned i = 0; i < 2; ++i)
                if (e.scan_code == cameraKeys[i].scan)
                    camera = down ? camera | 1u << i : camera & ~(1u << i);
            if (down && (e.scan_code == 0xa2 || e.scan_code == 0xa3))
                volume::Key(e.scan_code == 0xa2 ? 1 : -1);
            constexpr struct {
                int scan;
                unsigned button;
            } map[] = {{'5', pad::A},      {0xa7, pad::A},      {3, pad::A},       {'1', pad::B},
                       {'*', pad::Select}, {0x7f, pad::Select}, {'0', pad::Start}, {0xa5, pad::Menu},
                       {15, pad::Right},   {14, pad::Left},     {16, pad::Up},     {17, pad::Down},
                       {'6', pad::R},      {'4', pad::L},       {'2', pad::X},
                       {'3', pad::Y},      {0xa4, pad::Menu},   {0xc4, pad::Menu}};
            for (auto [scan, button] : map) {
                if (scan != e.scan_code)
                    continue;
                if (button == pad::Menu) {
                    input.menu |= down && !e.repeats;
                } else if (down) {
                    keys |= button;
                    input.buttons |= button;
                } else
                    keys &= ~button;
            }
            break;
        }
        case Kind::kPointerDown:
        case Kind::kPointerMove:
        case Kind::kPointerUp: {
            if (unsigned(e.pointer) >= fingers.size())
                break;
            auto &f = fingers[e.pointer];
            const bool down = e.kind == Kind::kPointerDown;
            const auto [x, y] = layout::FromWindow(e.x, e.y, width, height);
            if (input.page) {
                auto &t = input.touch;
                if (down && first < 0 && x >= 0) {
                    first = e.pointer;
                    t = {x, y, true, true, false};
                } else if (first == e.pointer) {
                    if (x >= 0) {
                        t.x = x;
                        t.y = y;
                    }
                    if (e.kind == Kind::kPointerUp) {
                        first = -1;
                        t.down = false;
                        t.ended = true;
                    }
                }
                f = {e.kind == Kind::kPointerUp ? Contact::Up : Contact::Ignored};
                break;
            }
            if (e.kind == Kind::kPointerUp) {
                input.swap |= f.kind == Contact::Small;
                f = {};
                break;
            }
            if (x < 0)
                break;
            // Where a finger lands decides what it is until it lifts. A
            // stroke that leaves the touch screen must not press a key.
            const auto stylus = layout::Screen(true, landscape, swapped);
            const auto key = layout::OnPad(x, y, landscape);
            if (down) {
                if (landscape) {
                    // A tap on the small screen swaps both. Beside the large
                    // one everything belongs to the keys.
                    const auto small = layout::Screen(!swapped, true, swapped);
                    const auto large = layout::Screen(swapped, true, swapped);
                    f = {small.Contains(x, y)                                            ? Contact::Small
                         : key.x >= 0 && (!large.Contains(x, y) || pad::Owns(key.x, key.y)) ? Contact::Keys
                         : swapped                                                       ? Contact::Stylus
                                                                                         : Contact::Ignored};
                } else
                    f = {key.x >= 0 ? Contact::Keys : y >= stylus.y ? Contact::Stylus : Contact::Ignored};
                f.x = x;
                f.y = y;
                f.cross = f.kind == Contact::Keys && pad::OnCross(key.x, key.y);
            }
            if (f.kind == Contact::Stylus) {
                const auto at = stylus.Stylus(x, y);
                f.x = at.x;
                f.y = at.y;
            } else if (f.kind == Contact::Keys) {
                // A thumb that leaves the keys lets go of them, except for the
                // directions. The pad has those at the same place either way.
                f.buttons = f.cross     ? pad::Directions(x, landscape ? y : y - layout::PadTop)
                            : key.x >= 0 ? pad::Hit(key.x, key.y)
                                         : 0;
            } else if (f.kind == Contact::Small && std::abs(x - f.x) + std::abs(y - f.y) > 16) {
                f = {Contact::Ignored}; // not a tap
            }
            // Preserve even a tap that ended between two emulated frames.
            if (down)
                collect(f);
            break;
        }
        default:
            break;
        }
    }
    input.buttons |= keys;
    input.record = camera;
    for (auto &f : fingers)
        collect(f);
    return true;
}

void Display::Quad(float left, float top, float w, float h, float u0, float u1, float v0, float v1) {
    const auto size = layout::Size(landscape);
    const float x = left * 2 / size.x - 1, y = 1 - top * 2 / size.y;
    const float r = x + w * 2 / size.x, b = y - h * 2 / size.y;
    const float v[] = {x, y, u0, v0, r, y, u1, v0, x, b, u0, v1, r, b, u1, v1};
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, v);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

void Display::Prepare() {
    gpu_stats::Bind(0);
    glViewport(0, 0, width, height);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
}

void Display::Screens(float gain) {
    glUseProgram(game);
    glUniform1f(gameGain, gain * 255.f / 63.f);
    for (int i : {int(swapped), int(!swapped)}) { // the large one first
        const auto r = layout::Screen(i, landscape, swapped);
        glUniform2f(scale, r.w / 256.f, r.h / 192.f);
        glBindTexture(GL_TEXTURE_2D, screens[i]);
        // The renderer also reads its own pictures, always at the centers
        // of the texels, where both filters agree.
        if (screens[i] != textures[i]) filter(GL_LINEAR);
        Quad(r.x, r.y, r.w, r.h);
    }
}

bool Display::Draw(void *top, void *bottom, const Input &input, int fps) {
    // The DS alternates front and back buffers. Keep an unchanged screen
    // resident, especially the touch screen while a battle animates above it.
    const void *current[2] = {top, bottom};
    bool upload[2];
    unsigned composed[2]{};
    for (int i = 0; i < 2; ++i) {
        composed[i] = compose::Screen(i, current[i]);
        screens[i] = composed[i] ? composed[i] : textures[i];
        if (composed[i]) {
            upload[i] = false;
            previous[i] = nullptr;
            ++profile::sample.reused;
            continue;
        }
        upload[i] = !previous[i] || previous[i] == current[i] ||
                    !EqualPixels(current[i], previous[i], 256 * 192);
        previous[i] = current[i];
        if (!upload[i])
            ++profile::sample.reused;
    }
    if (built != landscape) {
        pad::Build(landscape);
        if (textures[2]) glDeleteTextures(2, &textures[2]);
        textures[2] = textures[3] = 0;
        padChanges.clear();
        built = landscape;
    }
    const auto microphone = mic::Status();
    const auto patches = pad::Update({input.buttons, settings.rate ? (fps + 5) / 10 : -1,
                                    microphone.live     ? pad::State::MicOn
                                    : microphone.wanted ? pad::State::MicOff
                                                        : pad::State::NoMic,
                                    volume::Shown()},
                                   !textures[2]);
    if (!composed[0] && !composed[1] && !upload[0] && !upload[1] && patches.empty() && !stale)
        return true;
    if (guard::Lost())
        return true;
    stale = false;
    guard::Use use(guard::Present);
    Prepare();
    for (int i = 0; i < 2; i++) {
        if (!upload[i])
            continue;
        glBindTexture(GL_TEXTURE_2D, textures[i]);
        profile::sample.displayBytes += 256 * 192 * 4;
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 192, GL_RGBA, GL_UNSIGNED_BYTE, current[i]);
    }
    Screens(1);
    if (!textures[2])
        for (int i = 2; i < 4; ++i)
            textures[i] = texture(patches[0].w, patches[0].h, pad::Pixels(patches[0]), GL_NEAREST);
    else {
        if (!patches.empty())
            shownPad ^= 1;
        glBindTexture(GL_TEXTURE_2D, textures[shownPad]);
        if (!patches.empty()) {
            const auto put = [](const pad::Patch &p) {
                glTexSubImage2D(GL_TEXTURE_2D, 0, p.x, p.y, p.w, p.h, GL_RGBA, GL_UNSIGNED_BYTE, pad::Pixels(p));
                profile::sample.padBytes += p.w * p.h * 4;
            };
            for (const auto &p : patches) put(p);
            for (const auto &p : padChanges)
                if (std::find(patches.begin(), patches.end(), p) == patches.end()) put(p);
            padChanges = patches;
        }
    }
    glUseProgram(plain);
    glUniform1f(plainGain, 1);
    const auto size = layout::PadSize(landscape);
    if (landscape) {
        glEnable(GL_BLEND);
        glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        Quad(0, 0, layout::Strip, size.y, 0, .5f);
        Quad(layout::Height - layout::Strip, 0, layout::Strip, size.y, .5f, 1);
        glDisable(GL_BLEND);
    } else {
        constexpr float side = float(layout::Margin) / layout::Width;
        constexpr int rows = layout::PadY - layout::PadTop;
        const float split = float(rows) / size.y;
        Quad(0, layout::PadY, size.x, size.y - rows, 0, 1, split, 1);
        Quad(0, layout::PadTop, layout::Margin, rows, 0, side, 0, split);
        Quad(layout::Width - layout::Margin, layout::PadTop, layout::Margin, rows, 1 - side, 1, 0, split);
    }
    raster::EndTimer();
    profile::Timer swap(profile::sample.swap);
    return context->Swap().ok();
}

void Display::Upload(Sprite &sprite, const ui::Canvas &canvas) {
    if (sprite.id && sprite.w == canvas.w && sprite.h == canvas.h) {
        glBindTexture(GL_TEXTURE_2D, sprite.id);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, canvas.w, canvas.h, GL_RGBA, GL_UNSIGNED_BYTE,
                        canvas.pixels.data());
        return;
    }
    Release(sprite);
    sprite = {texture(canvas.w, canvas.h, canvas.pixels.data(), GL_NEAREST), canvas.w, canvas.h};
}
void Display::Release(Sprite &sprite) {
    if (sprite.id) glDeleteTextures(1, &sprite.id);
    sprite = {};
}
void Display::Begin() {
    Prepare();
    glUseProgram(plain);
}
void Display::Put(const Sprite &sprite, float x, float y, float gain) {
    glBindTexture(GL_TEXTURE_2D, sprite.id);
    glUniform1f(plainGain, gain);
    Quad(x, y, sprite.w, sprite.h);
}
void Display::PutGame(float gain) {
    Screens(gain);
    glUseProgram(plain);
}
bool Display::End() { return context->Swap().ok(); }
} // namespace belle
