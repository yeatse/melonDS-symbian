// SPDX-License-Identifier: GPL-3.0-or-later
#include "pad.h"
#include "layout.h"
#include "ui.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>

namespace belle::pad {
namespace {
using ui::Canvas;
struct Key {
    int x, y, w, h; // center and size
    unsigned button;
    const char16_t *label;
    int size;
};
struct Plan {
    int crossX, crossY, arm, half; // directions: middle, reach, half the thickness
    int infoX, infoY;              // microphone, frame rate and volume
    Key keys[8];
};
constexpr Plan plans[2] = {
    {66, 96, 56, 19, 180, 18,
     {{327, 95, 48, 48, A, u"A", 23}, {292, 130, 48, 48, B, u"B", 23},
      {292, 60, 48, 48, X, u"X", 23}, {257, 95, 48, 48, Y, u"Y", 23},
      {58, 18, 96, 32, L, u"L", 17}, {302, 18, 96, 32, R, u"R", 17},
      {153, 137, 48, 30, Select, u"SELECT", 11}, {207, 137, 48, 30, Start, u"START", 11}}},
    // Landscape: left strip, then right strip
    {80, 192, 66, 22, 80, 88,
     {{281, 192, 56, 56, A, u"A", 26}, {240, 233, 56, 56, B, u"B", 26},
      {240, 151, 56, 56, X, u"X", 26}, {199, 192, 56, 56, Y, u"Y", 26},
      {80, 32, 136, 44, L, u"L", 20}, {240, 32, 136, 44, R, u"R", 20},
      {80, 324, 68, 34, Select, u"SELECT", 13}, {240, 324, 68, 34, Start, u"START", 13}}}};
const Plan *plan = plans;
Canvas idle{0, 0}, held{0, 0}, shown{0, 0}, patch{0, 0};
State current;
constexpr unsigned Cross = Right | Left | Up | Down;

void key(Canvas &c, const Key &k, bool down) {
    const float x = k.x - k.w / 2.f, y = k.y - k.h / 2.f;
    const auto ink = down ? ui::Black : ui::Soft;
    c.Round(x, y, k.w, k.h, std::min(k.w, k.h) / 2.f, down ? ui::White : ui::Raised);
    // Capitals are about 0.7 of the font size
    c.Centered(k.x, k.y + (k.size * 7 + 10) / 20, k.size, k.label, ink);
}
void cross(Canvas &c, bool down) {
    const float x = plan->crossX, y = plan->crossY, a = plan->arm, t = plan->half;
    const auto base = down ? ui::White : ui::Raised;
    c.Round(x - a, y - t, a * 2, t * 2, 7, base);
    c.Round(x - t, y - a, t * 2, a * 2, 7, base);
    const auto ink = down ? ui::Black : ui::Quiet;
    const float tip = a - 10, back = tip - 5;
    for (int s : {-1, 1}) {
        c.Line(x + s * tip, y, x + s * back, y - 5, 2, ink);
        c.Line(x + s * tip, y, x + s * back, y + 5, 2, ink);
        c.Line(x, y + s * tip, x - 5, y + s * back, 2, ink);
        c.Line(x, y + s * tip, x + 5, y + s * back, 2, ink);
    }
}
struct Box {
    int l = 4096, t = 4096, r = 0, b = 0;
    void Add(int x, int y, int w, int h) {
        l = std::min(l, std::max(0, x));
        t = std::min(t, std::max(0, y));
        r = std::max(r, std::min(shown.w, x + w));
        b = std::max(b, std::min(shown.h, y + h));
    }
};
// The corners outside the radius belong to the neighbors
void copy(const Canvas &from, Box &box, int x, int y, int w, int h, int radius = 0) {
    Box part;
    part.Add(x, y, w, h);
    for (int j = part.t; j < part.b; ++j) {
        const int dy = std::max(y + radius - j - 1, j - (y + h - radius));
        int cut = 0;
        while (dy > 0 && cut < radius && (radius - cut) * (radius - cut) + dy * dy > radius * radius)
            ++cut;
        const int l = std::max(part.l, x + cut), r = std::min(part.r, x + w - cut);
        if (l < r) std::copy_n(from.pixels.data() + j * from.w + l, r - l, shown.Row(j) + l);
    }
    box.Add(x, y, w, h);
}
} // namespace

void Meter(Canvas &c, int cx, int cy, int volume) {
    for (int i = 0; i < 10; ++i)
        c.Round(cx - 34.5f + i * 7, cy - 6, 4, 12, 2, i < volume ? ui::White : ui::Gray(58));
}

void Build(bool landscape) {
    plan = &plans[landscape];
    const auto size = layout::PadSize(landscape);
    for (auto [canvas, down] : {std::pair{&idle, false}, std::pair{&held, true}}) {
        *canvas = Canvas(size.x, size.y);
        cross(*canvas, down);
        for (const auto &k : plan->keys) key(*canvas, k, down);
    }
    shown = patch = idle;
    current = {};
}

Patch Update(const State &state, bool all) {
    const unsigned changed = state.buttons ^ current.buttons;
    Box box;
    for (const auto &k : plan->keys)
        if (changed & k.button)
            copy(state.buttons & k.button ? held : idle, box, k.x - k.w / 2 - 1, k.y - k.h / 2 - 1,
                 k.w + 2, k.h + 2, std::min(k.w, k.h) / 2 + 1);
    // An arm lights up from the hub outwards, and diagonals light two.
    const struct {
        unsigned button;
        int x, y;
    } arms[] = {{Right, 1, 0}, {Left, -1, 0}, {Up, 0, -1}, {Down, 0, 1}};
    for (const auto &a : arms) {
        if (!(changed & a.button)) continue;
        const int reach = plan->arm - plan->half + 1, wide = plan->half * 2;
        const int x = plan->crossX + (a.x > 0 ? plan->half : a.x < 0 ? -plan->half - reach : -plan->half);
        const int y = plan->crossY + (a.y > 0 ? plan->half : a.y < 0 ? -plan->half - reach : -plan->half);
        copy(state.buttons & a.button ? held : idle, box, x, y, a.x ? reach : wide,
             a.y ? reach : wide);
    }
    if (all || state.rate != current.rate || state.mic != current.mic ||
        state.volume != current.volume) {
        copy(idle, box, plan->infoX - 50, plan->infoY - 16, 100, 32);
        if (state.volume >= 0)
            Meter(shown, plan->infoX, plan->infoY, state.volume);
        else if (state.rate >= 0) {
            char text[12];
            std::snprintf(text, sizeof(text), "%d", state.rate);
            shown.Centered(plan->infoX, plan->infoY + 5, 14, ui::Ascii(text), ui::Quiet);
        }
        if (state.mic) shown.Round(plan->infoX + 42, plan->infoY - 3.5f, 7, 7, 3.5f, ui::Live);
    }
    current = state;
    if (all) return {0, 0, shown.w, shown.h, shown.pixels.data()};
    if (box.l >= box.r) return {};
    // GLES 2 uploads tightly packed rows only
    auto *out = patch.pixels.data();
    for (int y = box.t; y < box.b; ++y) out = std::copy(shown.Row(y) + box.l, shown.Row(y) + box.r, out);
    return {box.l, box.t, box.r - box.l, box.b - box.t, patch.pixels.data()};
}

unsigned Hit(int x, int y) {
    if (x < plan->crossX + plan->arm + 5 && y <= plan->crossY + plan->arm + 5 && y >= plan->crossY - plan->arm - 5) {
        const int dx = x - plan->crossX, dy = y - plan->crossY;
        unsigned result = 0;
        if (std::abs(dx) > 8 && std::abs(dx) * 2 >= std::abs(dy)) result |= dx < 0 ? Left : Right;
        if (std::abs(dy) > 8 && std::abs(dy) * 2 >= std::abs(dx)) result |= dy < 0 ? Up : Down;
        return result;
    }
    // The gap between two of A, B, X and Y presses both: many games want
    // one held for running while the same thumb taps the other.
    int first = 1 << 30, second = first;
    unsigned nearest = 0, next = 0;
    for (const auto &k : plan->keys) {
        const int dx = std::abs(x - k.x), dy = std::abs(y - k.y);
        if (dx > k.w / 2 + 12 || dy > k.h / 2 + 12) continue;
        const int ex = std::max(0, dx - k.w / 2 + k.h / 2), d = k.w > k.h ? ex * ex + dy * dy
                                                                        : dx * dx + dy * dy;
        if (d < first) {
            second = first;
            next = nearest;
            first = d;
            nearest = k.button;
        } else if (d < second) {
            second = d;
            next = k.button;
        }
    }
    constexpr unsigned face = A | B | X | Y;
    const int edge = plan->keys[0].w / 2 - 1;
    if ((nearest & face) && (next & face) && first > edge * edge && second < (edge + 8) * (edge + 8))
        return nearest | next;
    return nearest;
}
} // namespace belle::pad
