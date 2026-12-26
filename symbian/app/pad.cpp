// SPDX-License-Identifier: GPL-3.0-or-later
#include "pad.h"
#include "layout.h"
#include "ui.h"
#include <algorithm>
#include <cmath>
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
    // The rows below the screens limit the height, so A, B, X and Y lie wider
    // than high. SELECT and START take the corners between them and the cross.
    {77, 293, 75, 27, 171, 238,
     {{328, 293, 60, 60, A, u"A", 0}, {269, 339, 60, 60, B, u"B", 0},
      {269, 247, 60, 60, X, u"X", 0}, {210, 293, 60, 60, Y, u"Y", 0},
      {17, 112, 32, 200, L, u"L", 0}, {343, 112, 32, 200, R, u"R", 0},
      {139, 353, 54, 28, Select, u"SELECT", 11}, {200, 353, 54, 28, Start, u"START", 11}}},
    // Landscape: left panel, then right panel
    {84, 234, 78, 28, 36, 18,
     {{318, 234, 60, 60, A, u"A", 0}, {266, 286, 60, 60, B, u"B", 0},
      {266, 182, 60, 60, X, u"X", 0}, {214, 234, 60, 60, Y, u"Y", 0},
      {52, 125, 88, 38, L, u"L", 0}, {300, 125, 88, 38, R, u"R", 0},
      {40, 338, 66, 30, Select, u"SELECT", 12}, {312, 338, 66, 30, Start, u"START", 12}}}};
const Plan *plan = plans;
Canvas idle{0, 0}, held{0, 0}, shown{0, 0};
std::vector<ui::Color> packed;
State current;
constexpr unsigned Cross = Right | Left | Up | Down;

// Keys are white and translucent: a faint fill, a bright ring and a dark rim,
// so that they show on bright and dark pictures.
struct Point {
    float x, y;
};
float cover(float d) { return std::clamp(.5f - d, 0.f, 1.f); }
// Distances to the edge of a shape in the middle, negative inside
float box(float x, float y, float w, float h, float r) {
    const float qx = std::fabs(x) - w + r, qy = std::fabs(y) - h + r;
    const float ox = std::max(qx, 0.f), oy = std::max(qy, 0.f);
    return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.f) - r;
}
float line(float x, float y, Point a, Point b) {
    const float bx = b.x - a.x, by = b.y - a.y, px = x - a.x, py = y - a.y;
    const float t = std::clamp((px * bx + py * by) / (bx * bx + by * by), 0.f, 1.f);
    return std::hypot(px - bx * t, py - by * t);
}
// Letters are strokes in a box 18 pixels high. A point at 99 starts a new one.
constexpr Point Break{99, 99};
constexpr Point letterA[] = {{-6.5f, 9}, {0, -9}, {6.5f, 9}, Break, {-4, 3.5f}, {4, 3.5f}};
constexpr Point letterB[] = {{-5, 0}, {1.5f, 0}, {4.5f, -2}, {4.5f, -7}, {1.5f, -9}, {-5, -9},
                             {-5, 9}, {2, 9}, {5.5f, 6.5f}, {5.5f, 2.5f}, {2, 0}};
constexpr Point letterX[] = {{-6, -9}, {6, 9}, Break, {6, -9}, {-6, 9}};
constexpr Point letterY[] = {{-6.5f, -9}, {0, 0}, {6.5f, -9}, Break, {0, 0}, {0, 9}};
constexpr Point letterL[] = {{-4.5f, -9}, {-4.5f, 9}, {5, 9}};
constexpr Point letterR[] = {{-5, 9}, {-5, -9}, {1.5f, -9}, {5, -6.5f}, {5, -2.5f}, {1.5f, 0}, {-5, 0},
                             Break, {0, 0}, {5.5f, 9}};
template <unsigned N> float strokes(const Point (&p)[N], float x, float y) {
    float best = 99;
    for (unsigned i = 0; i + 1 < N; ++i)
        if (p[i].x != Break.x && p[i + 1].x != Break.x)
            best = std::min(best, line(x, y, p[i], p[i + 1]));
    return best - 1.3f;
}
float letter(char16_t name, float x, float y) {
    if (std::max(std::fabs(x), std::fabs(y)) > 14) return 99;
    switch (name) {
    case 'A': return strokes(letterA, x, y);
    case 'B': return strokes(letterB, x, y);
    case 'X': return strokes(letterX, x, y);
    case 'Y': return strokes(letterY, x, y);
    case 'L': return strokes(letterL, x * 1.25f, y * 1.25f) * .8f;
    default: return strokes(letterR, x * 1.25f, y * 1.25f) * .8f;
    }
}
constexpr ui::Color Ink = 0xffffffff, Shade = 0xff000000;
void outline(Canvas &c, int x, int y, float edge, bool down) {
    const auto put = [&](ui::Color color, float a) { c.Blend(x, y, color, unsigned(a * 255 + .5f)); };
    put(Shade, .28f * cover(std::fabs(edge - .8f) - 1.6f));
    put(Ink, (down ? .42f : .12f) * cover(edge));
    put(Ink, (down ? .95f : .7f) * cover(std::fabs(edge + 1) - 1));
}
void glyph(Canvas &c, int x, int y, float edge, bool down) {
    c.Blend(x, y, Shade, unsigned(.35f * 255 * cover(edge - 1.2f)));
    c.Blend(x, y, Ink, unsigned((down ? 1.f : .88f) * 255 * cover(edge)));
}
void key(Canvas &c, const Key &k, bool down) {
    const float w = k.w / 2.f - 1, h = k.h / 2.f - 1;
    for (int y = k.y - k.h / 2 - 2; y < k.y + k.h / 2 + 2; ++y)
        for (int x = k.x - k.w / 2 - 2; x < k.x + k.w / 2 + 2; ++x) {
            const float px = x + .5f - k.x, py = y + .5f - k.y;
            outline(c, x, y, box(px, py, w, h, std::min(w, h)), down);
            if (!k.size) glyph(c, x, y, letter(*k.label, px, py), down);
        }
    // Capitals are about 0.7 of the font size
    if (k.size) c.Centered(k.x, k.y + (k.size * 7 + 10) / 20, k.size, k.label, down ? Ink : ui::Gray(225), true);
}
void cross(Canvas &c, bool down) {
    const float a = plan->arm, t = plan->half;
    for (int y = plan->crossY - plan->arm - 2; y < plan->crossY + plan->arm + 2; ++y)
        for (int x = plan->crossX - plan->arm - 2; x < plan->crossX + plan->arm + 2; ++x) {
            const float px = x + .5f - plan->crossX, py = y + .5f - plan->crossY;
            const float edge = std::min(box(px, py, a - 1, t - 1, 9), box(px, py, t - 1, a - 1, 9));
            outline(c, x, y, edge, down);
            // A triangle on each arm
            const float along = std::max(std::fabs(px), std::fabs(py)), across = std::min(std::fabs(px), std::fabs(py));
            const float tip = a - 10;
            glyph(c, x, y, std::max(tip - 8 - along, (along - tip) * .707f + across * .707f), down);
        }
}
// The corners outside the radius belong to the neighbors
void copy(const Canvas &from, std::vector<Patch> &out, int x, int y, int w, int h, int radius = 0) {
    const int left = std::max(0, x), right = std::min(shown.w, x + w);
    const int top = std::max(0, y), bottom = std::min(shown.h, y + h);
    for (int j = top; j < bottom; ++j) {
        const int dy = std::max(y + radius - j - 1, j - (y + h - radius));
        int cut = 0;
        while (dy > 0 && cut < radius && (radius - cut) * (radius - cut) + dy * dy > radius * radius)
            ++cut;
        const int l = std::max(left, x + cut), r = std::min(right, x + w - cut);
        if (l < r) std::copy_n(from.pixels.data() + j * from.w + l, r - l, shown.Row(j) + l);
    }
    out.push_back({left, top, right - left, bottom - top});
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
        *canvas = Canvas(size.x, size.y, 0);
        cross(*canvas, down);
        for (const auto &k : plan->keys) key(*canvas, k, down);
    }
    shown = idle;
    current = {};
}

std::vector<Patch> Update(const State &state, bool all) {
    const unsigned changed = state.buttons ^ current.buttons;
    std::vector<Patch> out;
    for (const auto &k : plan->keys)
        if (changed & k.button)
            copy(state.buttons & k.button ? held : idle, out, k.x - k.w / 2 - 2, k.y - k.h / 2 - 2,
                 k.w + 4, k.h + 4, std::min(k.w, k.h) / 2 + 2);
    // An arm lights up from the hub outwards, and diagonals light two.
    const struct {
        unsigned button;
        int x, y;
    } arms[] = {{Right, 1, 0}, {Left, -1, 0}, {Up, 0, -1}, {Down, 0, 1}};
    for (const auto &a : arms) {
        if (!(changed & a.button)) continue;
        const int reach = plan->arm - plan->half + 2, wide = plan->half * 2;
        const int x = plan->crossX + (a.x > 0 ? plan->half : a.x < 0 ? -plan->half - reach : -plan->half);
        const int y = plan->crossY + (a.y > 0 ? plan->half : a.y < 0 ? -plan->half - reach : -plan->half);
        copy(state.buttons & a.button ? held : idle, out, x, y, a.x ? reach : wide,
             a.y ? reach : wide);
    }
    if (all || state.rate != current.rate || state.mic != current.mic ||
        state.volume != current.volume) {
        copy(idle, out, plan->infoX - 50, plan->infoY - 16, 100, 32);
        if (state.volume >= 0)
            Meter(shown, plan->infoX, plan->infoY, state.volume);
        else if (state.rate >= 0) {
            char text[12];
            std::snprintf(text, sizeof(text), "%d", state.rate);
            shown.Centered(plan->infoX, plan->infoY + 5, 14, ui::Ascii(text), ui::Quiet);
        }
        if (state.mic)
            shown.Round(plan->infoX + 42, plan->infoY - 3.5f, 7, 7, 3.5f,
                        state.mic == State::MicOn ? ui::Live : ui::Soft);
    }
    current = state;
    if (all) return {{0, 0, shown.w, shown.h}};
    return out;
}

const std::uint32_t *Pixels(const Patch &p) {
    if (p.w == shown.w) return shown.Row(p.y);
    packed.clear();
    for (int y = p.y; y < p.y + p.h; ++y)
        packed.insert(packed.end(), shown.Row(y) + p.x, shown.Row(y) + p.x + p.w);
    return packed.data();
}

bool Owns(int x, int y) {
    const int dx = std::abs(x - plan->crossX), dy = std::abs(y - plan->crossY);
    if (std::max(dx, dy) <= plan->arm + 6 && std::min(dx, dy) <= plan->half + 16) return true;
    for (const auto &k : plan->keys)
        if (std::abs(x - k.x) <= k.w / 2 + 5 && std::abs(y - k.y) <= k.h / 2 + 5) return true;
    return false;
}

bool OnCross(int x, int y) {
    // Keys may lie in the corners of the cross
    for (const auto &k : plan->keys)
        if (std::abs(x - k.x) <= k.w / 2 + 3 && std::abs(y - k.y) <= k.h / 2 + 3) return false;
    const int reach = plan->arm + 8;
    return std::abs(x - plan->crossX) <= reach && std::abs(y - plan->crossY) <= reach;
}

unsigned Directions(int x, int y) {
    const int dx = x - plan->crossX, dy = y - plan->crossY;
    unsigned result = 0;
    if (std::abs(dx) > 8 && std::abs(dx) * 2 >= std::abs(dy)) result |= dx < 0 ? Left : Right;
    if (std::abs(dy) > 8 && std::abs(dy) * 2 >= std::abs(dx)) result |= dy < 0 ? Up : Down;
    return result;
}

unsigned Hit(int x, int y) {
    // The nearest key, also if the finger is a little beside it. The middle of
    // the gap between two of A, B, X and Y presses both: many games want one held for running
    // while the same thumb taps the other.
    float first = 16, second = first;
    unsigned nearest = 0, next = 0;
    for (const auto &k : plan->keys) {
        const float r = std::min(k.w, k.h) / 2.f, d = box(x - k.x, y - k.y, k.w / 2.f, k.h / 2.f, r);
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
    if ((nearest & face) && (next & face) && second < 11) return nearest | next;
    return nearest;
}
} // namespace belle::pad
