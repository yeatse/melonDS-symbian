// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace belle::layout {
constexpr int Width = 360, Height = 640;
struct Point {
    int x, y;
};
struct Rect {
    int x, y, w, h;
    constexpr bool Contains(int px, int py) const {
        return px >= x && px < x + w && py >= y && py < y + h;
    }
    // Position on the DS touch screen. A finger that slid off stays on the edge.
    constexpr Point Stylus(int px, int py) const {
        const int sx = (2 * (px - x) + 1) * 128 / w, sy = (2 * (py - y) + 1) * 96 / h;
        return {sx < 0 ? 0 : sx > 255 ? 255 : sx, sy < 0 ? 0 : sy > 191 ? 191 : sy};
    }
};
// The size of what is drawn: landscape has the top of the phone on the left.
constexpr Point Size(bool landscape) {
    return landscape ? Point{Height, Width} : Point{Width, Height};
}
// One screen is large and the other small. Portrait keeps 154 rows below them
// for the keys. In landscape the large one fills the height in the middle, the
// other is a picture in the top right corner, and the keys lie over both.
constexpr Rect Screen(bool lower, bool landscape, bool swapped) {
    const bool large = lower == swapped;
    if (landscape) return large ? Rect{80, 0, 480, 360} : Rect{504, 6, 128, 96};
    return large ? Rect{0, lower ? 216 : 0, 360, 270} : Rect{36, lower ? 270 : 0, 288, 216};
}
constexpr int PadY = 486, Strip = 176;
// The pad is one picture. In landscape its halves go to the two sides.
constexpr Point PadSize(bool landscape) {
    return landscape ? Point{Strip * 2, Width} : Point{Width, Height - PadY};
}
constexpr Point OnPad(int x, int y, bool landscape) {
    if (!landscape) return y >= PadY ? Point{x, y - PadY} : Point{-1, -1};
    return x < Strip ? Point{x, y} : x >= Height - Strip ? Point{x - Height + Strip * 2, y} : Point{-1, -1};
}
// The surface is portrait, except that some Belle configurations keep a
// landscape one after rotation. Both have the top of the phone at the same
// place, so at most one quarter-turn is needed.
constexpr Point FromWindow(int x, int y, int w, int h, bool landscape) {
    if (unsigned(x) >= unsigned(w) || unsigned(y) >= unsigned(h) || w <= 0 || h <= 0) return {-1, -1};
    const Point size = Size(landscape);
    if ((w > h) == landscape) return {x * size.x / w, y * size.y / h};
    if (landscape) return {y * size.x / h, (w - 1 - x) * size.y / w};
    return {(h - 1 - y) * size.x / h, x * size.y / w};
}
} // namespace belle::layout
