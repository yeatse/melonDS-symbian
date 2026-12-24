// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>

namespace belle::profile {
using Counter = std::uint32_t;
struct Sample {
    Counter raster = 0, lines = 0, core = 0, present = 0, pcm = 0;
    Counter frames = 0, redraw = 0, glFrames = 0, draws = 0, polygons = 0;
    Counter batches = 0, lines2D = 0, tileRows = 0, reads = 0, cpuLines = 0, sprites = 0;
    Counter softBytes = 0, reusedBatches = 0, reusedRows = 0;
    Counter padBytes = 0, swap = 0, texBytes = 0, objBytes = 0, bgBytes = 0, auxBytes = 0;
    Counter mix = 0;  // composing the 2D engines, with uploads
    Counter area = 0; // pixels that the passes of the 2D engines covered
    Counter vertices = 0, geometry = 0, vertexUpload = 0;
    Counter gpuUs = 0, timed = 0, switches = 0, displayBytes = 0;
    Counter clearBitmap = 0, reason2D[6]{};
    Counter readback = 0, uploads = 0, reused = 0, fallback = 0, captured = 0;
};
extern Sample sample;
#ifdef MELONDS_DIAGNOSTICS
extern bool enabled;
// Frame phase timings for the device log. Cheap enough for normal play.
extern bool timing;
#else
constexpr bool enabled = false, timing = false;
#endif
extern Counter linePhase;
inline Counter frame = 0;
Counter Clock();
struct Timer {
    Counter &dest;
    Counter start;
    Timer(Counter &dest, bool active = true) : dest(dest), start(timing && active ? Clock() : 0) {}
    ~Timer() {
        if (start)
            dest += Clock() - start;
    }
};
} // namespace belle::profile
