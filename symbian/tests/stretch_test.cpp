// SPDX-License-Identifier: GPL-3.0-or-later
// The pitch has to stay the same at every speed, without clicks or gaps.
#include "../app/stretch.h"
#include <cmath>
#include <cstdio>
#include <functional>
#include <vector>

using belle::Stretch;
static int failures;

// Goertzel's algorithm over the last two seconds
static double Power(const std::vector<float> &s, double hz, double rate) {
    const float k = float(2 * std::cos(2 * M_PI * hz / rate));
    double a = 0, b = 0;
    for (float x : s) {
        const double c = x + k * a - b;
        b = a;
        a = c;
    }
    return a * a + b * b - k * a * b;
}
static void Run(const char *name, std::function<double(double)> fps, unsigned block, double hz, double tolerance) {
    constexpr double Device = 48000, Native = 32728;
    static Stretch::Ring ring;
    Stretch s;
    s.Restart(0);
    unsigned head = 0;
    double nextFrame = 0, phase = 0;
    int jumps = 0;
    std::vector<int> out;
    unsigned dropped = 0;
    for (double t = 0; t < 8; t += block / Device) {
        while (nextFrame <= t) {
            nextFrame += 1 / fps(nextFrame);
            if (head - s.Keep() + 547 > Stretch::Capacity) {
                ++dropped;
                continue;
            }
            for (int i = 0; i < 547; ++i, ++head) {
                phase += hz / Native;
                const double v = 9000 * std::sin(2 * M_PI * phase) + 3000 * std::sin(4 * M_PI * phase);
                ring[head % Stretch::Capacity][0] = ring[head % Stretch::Capacity][1] = short(v);
            }
        }
        const unsigned before = s.pos;
        s.Render(ring, head, block, unsigned(Native * 16384 / Device), [&](int l, int) { out.push_back(l); });
        jumps += s.bending;
        if (int(head - s.pos) < 0) {
            printf("%s: read past the end at %.2f, from %u\n", name, t, before);
            ++failures;
            return;
        }
    }
    out.erase(out.begin(), out.begin() + 2 * 48000);
    std::vector<float> tail(out.end() - 96000, out.end());
    for (std::size_t i = 0; i < tail.size(); ++i)
        tail[i] *= float(.5 - .5 * std::cos(2 * M_PI * i / tail.size()));
    double best = 0, power = 0;
    for (double f = hz * .5; f < hz * 1.5; f += .5)
        if (const double p = Power(tail, f, Device); p > power)
            power = p, best = f;
    int click = 0, silent = 0, peak = 0;
    for (std::size_t i = 1; i < out.size(); ++i) {
        click = std::max(click, std::abs(out[i] - out[i - 1]));
        peak = std::max(peak, std::abs(out[i]));
    }
    for (std::size_t i = 0; i + 480 < out.size(); i += 480) {
        int most = 0;
        for (int k = 0; k < 480; ++k)
            most = std::max(most, std::abs(out[i + k]));
        silent += most < 3000;
    }
    const double slope = 2 * M_PI * hz / Device * (9000 + 2 * 3000);
    const bool ok = std::abs(best / hz - 1) < tolerance && click < slope * 1.6 + 200 && !silent && !dropped;
    printf("%-22s %5.0f Hz block %4u: heard %6.1f Hz, largest step %5d of %5.0f, silent %d, dropped %u, bending %d%% %s\n",
           name, hz, block, best, click, slope, silent, dropped, int(jumps * 100 / (8 * Device / block)), ok ? "ok" : "FAILED");
    failures += !ok;
}
int main() {
    for (unsigned block : {512u, 1024u, 2048u, 4096u})
        for (double hz : {130., 440., 1000.}) {
            Run("full speed", [](double) { return 59.83; }, block, hz, .006);
            Run("45", [](double) { return 45; }, block, hz, .02);
            Run("35", [](double) { return 35; }, block, hz, .02);
            Run("20", [](double) { return 20; }, block, hz, .02);
            Run("uneven 25 to 60", [](double t) { return int(t * 2) % 2 ? 25 : 59.8; }, block, hz, .02);
        }
    printf("%d failures\n", failures);
    return failures != 0;
}
