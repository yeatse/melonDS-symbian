// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "ui.h"
#include <cstdint>
#include <vector>

namespace belle::pad {
enum Button : unsigned {
    A = 1,
    B = 2,
    Select = 4,
    Start = 8,
    Right = 16,
    Left = 32,
    Up = 64,
    Down = 128,
    R = 256,
    L = 512,
    X = 1024,
    Y = 2048,
    Menu = 4096 // the call key of the phone, not on the pad
};
// What the pad shows. It is repainted where two states differ.
struct State {
    unsigned buttons = 0;
    int rate = -1; // frames per second, -1 hides them
    enum Mic { NoMic, MicOff, MicOn } mic = NoMic;
    int volume = -1; // 0 to 10 for a moment after a change
    bool operator==(const State &) const = default;
};
struct Patch {
    int x, y, w, h;
    bool operator==(const Patch &) const = default;
};
void Build(bool landscape);
// Draws a state over the previous one and returns a box for each part that
// changed, or the whole pad. One box around all of them would soon be the whole
// pad as well, whose upload takes the phone 10 ms.
std::vector<Patch> Update(const State &state, bool all);
// The rows of a box without gaps, as GLES 2 wants them. Valid until the next call.
const std::uint32_t *Pixels(const Patch &patch);
unsigned Hit(int x, int y);
// Whether a finger lands on the direction pad, and what it means there. It keeps
// steering when it slides off, so the position may be anywhere.
bool OnCross(int x, int y);
unsigned Directions(int x, int y);
// Whether a finger that lands here means a key and not the picture below it
bool Owns(int x, int y);
void Meter(ui::Canvas &canvas, int cx, int cy, int volume);
} // namespace belle::pad
