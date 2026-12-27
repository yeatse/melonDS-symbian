// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <array>
#include <memory>
#include "pad.h"
#include "ui.h"
#include "symbian/api/display/window_surface.h"
#include "symbian/api/display/gles_window_context.h"

namespace belle {
unsigned CompileShader(unsigned type, const char *src);
namespace display = symbian::api::display;
enum class Orientation { Auto, Portrait, Landscape };
struct Input {
    // Game: DS keys, and the stylus or -1
    unsigned buttons = 0;
    int x = -1, y = -1;
    bool menu = false; // the menu key was pressed
    bool swap = false; // the small screen was tapped, in landscape
    bool record = false; // the camera key is held
    // Library and menu: the first finger in window coordinates. A quick tap
    // may begin and end in the same poll.
    struct {
        int x = 0, y = 0;
        bool down = false, began = false, ended = false;
    } touch;
    bool page = false; // fingers go to touch instead of the DS
    bool focused = true;
    bool returned = false; // to the front
    bool refresh = false;  // the page is no longer in the window, or that turned
};

// One texture of the library or the menu
struct Sprite {
    unsigned id = 0;
    int w = 0, h = 0;
};

class Display {
  public:
    bool Init();
    bool Poll(Input &input);
    // Takes the camera key from the system. Only while in front, as a captured
    // key also arrives in the background.
    void Capture(bool on);
    bool Draw(void *top, void *bottom, const Input &input, int fps);
    void ResetInput();
    // Asks the system to turn the window with the phone or to keep it one way.
    // The picture always has the shape of the window.
    void Orient(Orientation orientation);
    bool Landscape() const { return landscape; }
    bool swapped = false; // the lower screen is the large one, in landscape

    // Pages are drawn from sprites between Begin and End. Everything is
    // opaque; gain darkens towards the black background.
    void Upload(Sprite &sprite, const ui::Canvas &canvas);
    void Release(Sprite &sprite);
    void Begin();
    void Put(const Sprite &sprite, float x, float y, float gain = 1);
    void PutGame(float gain); // the last picture of both screens
    bool End();

  private:
    struct Contact {
        enum { Up, Stylus, Keys, Small, Ignored } kind = Up;
        unsigned buttons = 0;
        int x = -1, y = -1;
        bool cross = false; // landed on the direction pad
    };
    std::array<Contact, 10> fingers{};
    int first = -1; // the finger that pages follow
    unsigned keys = 0, camera = 0; // camera: a bit for halfway and for fully pressed
    bool captured = false;
    std::unique_ptr<display::WindowSurface> window;
    std::unique_ptr<display::GlesWindowContext> context;
    // Both screens, then the pad twice: a key changes the picture that is not
    // shown, as the driver would wait for the GPU otherwise.
    unsigned textures[4]{}, shownPad = 2, screens[2]{}, game = 0, plain = 0;
    int width = 0, height = 0, scale = -1, gameGain = -1, plainGain = -1;
    const void *previous[2]{};
    std::vector<pad::Patch> padChanges; // what the hidden pad lacks
    bool stale = true, landscape = false;
    int built = -1; // orientation of the pad texture
    bool Resize();
    void Prepare();
    void ClearInput();
    void Quad(float x, float y, float w, float h, float u0 = 0, float u1 = 1, float v0 = 0, float v1 = 1);
    void Screens(float gain);
};
} // namespace belle
