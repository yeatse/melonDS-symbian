// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <string>
#include <vector>
class RFs;

namespace belle::ui {
// Bytes in memory are R, G, B, A. On a canvas that is not opaque the color is
// already multiplied by its alpha.
using Color = std::uint32_t;
using String = std::u16string;
constexpr Color Gray(unsigned v) { return 0xff000000 | v * 0x010101; }
// Black is the bezel of the phone. Game icons bring the only colors, apart
// from the dot which tells that the microphone is open.
constexpr Color Black = Gray(0), Raised = Gray(30), Quiet = Gray(134), Soft = Gray(190),
                White = Gray(244), Live = 0xff0a9fff;

bool Open(RFs &fs); // fonts stay open until Close
void Close();

struct Canvas {
    std::vector<Color> pixels;
    int w, h;
    Canvas(int width, int height, Color fill = Black) : pixels(width * height, fill), w(width), h(height) {}
    Color *Row(int y) { return pixels.data() + y * w; }
    void Clear(Color c = Black);
    void Blend(int x, int y, Color c, unsigned alpha);
    void Fill(int x, int y, int width, int height, Color c);
    // Shapes with smooth edges. A disc is a round box with r = half its size.
    void Round(float x, float y, float width, float height, float r, Color c);
    void Line(float x0, float y0, float x1, float y1, float thickness, Color c);
    // Text is cut with an ellipsis at the given width. Returns its end.
    int Text(int x, int baseline, int size, const String &s, Color c, int width = 4096,
             bool bold = false);
    void Centered(int cx, int baseline, int size, const String &s, Color c, bool bold = false);
};
int Width(int size, const String &s, bool bold = false);
String Ascii(const char *s);
} // namespace belle::ui
