// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdlib>

namespace belle {
// Plays the sound of a game that runs slower or faster than the device
// without a change of the pitch. The sound continues as it is, and now and
// then jumps back or ahead by a few milliseconds to where the wave looks the
// same, with a short crossfade. At full speed nothing is touched.
// All positions count stereo frames at the rate of the DS mixer.
struct Stretch {
    static constexpr unsigned Capacity = 16384, History = 2048;
    static constexpr int Hop = 384, Fade = 128, Match = 192, Least = 96, Reach = 200;
    static constexpr int Reserve = 1100; // two frames of the DS
    using Ring = std::int16_t[Capacity][2];

    unsigned pos = 0;   // the next frame to play
    unsigned origin = 0, last = 0;
    unsigned fraction = 0;
    int other = 0, fade = 0; // distance to the wave that fades out, and how much is left
    int hop = 0;
    float rate = 1, drift = 0, speed = 1, gain = 0;
    bool playing = false, bending = false;

    // Forgets everything before the given position.
    void Restart(unsigned head) {
        pos = origin = last = head;
        fraction = 0;
        fade = hop = 0;
        rate = 1;
        drift = gain = 0;
        speed = 1;
        playing = bending = false;
    }
    // The writer may overwrite what lies before this.
    unsigned Keep() const { return pos - std::min(pos - origin, History); }

    // Calls put(left, right) count times. ratio: frames per output frame, 16.14
    template <class Put> void Render(const Ring &ring, unsigned head, unsigned count, unsigned ratio, Put &&put) {
        const int need = int(std::uint64_t(count) * ratio >> 14), target = need + Reserve;
        const int level = int(head - pos);
        if (!playing) {
            if (level < target) {
                last = head;
                for (unsigned i = 0; i < count; ++i)
                    put(0, 0);
                return;
            }
            playing = true;
        } else {
            const float share = float(need) / float(need + 12000);
            rate += (float(int(head - last)) / float(std::max(1, need)) - rate) * share;
        }
        last = head;
        const float error = float(level - target) / 16000;
        const float wish = std::clamp(rate + error, .2f, 1.6f);
        bending = bending ? wish < .97f || wish > 1.05f : wish < .93f || wish > 1.1f;
        speed = bending ? wish : 1;
        if (!bending) {
            // The clocks of the phone and of the DS differ a little.
            ratio += int(float(ratio) * std::clamp(error * .25f, -.004f, .004f));
            drift = 0;
        }
        // Next to nothing arrives: silence is better than a buzz.
        const float loud = std::clamp((rate - .08f) * 8, 0.f, 1.f), slope = (loud - gain) / float(std::max(1u, count));
        for (unsigned i = 0; i < count; ++i) {
            if (hop <= 0)
                Decide(ring, head);
            if (fade <= 0 && speed == 1 && gain == 1 && loud == 1) {
                // Nothing but a change of the sample rate, up to the next hop
                for (;; ++i) {
                    put(At(ring, pos, 0), At(ring, pos, 1));
                    fraction += ratio;
                    const int step = fraction >> 14;
                    fraction &= 16383;
                    pos += step;
                    hop -= step;
                    if (hop <= 0 || i + 1 == count)
                        break;
                }
                continue;
            }
            int value[2];
            for (int side = 0; side < 2; ++side) {
                value[side] = At(ring, pos, side);
                if (fade > 0)
                    value[side] += (At(ring, pos + other, side) - value[side]) * fade / Fade;
                value[side] = int(float(value[side]) * gain);
            }
            put(value[0], value[1]);
            gain += slope;
            fraction += ratio;
            const int step = fraction >> 14;
            fraction &= 16383;
            pos += step;
            hop -= step;
            fade -= step;
            drift += float(step) * (1 - speed);
        }
        gain = loud; // the steps may miss it by a rounding error
    }

private:
    int At(const Ring &ring, unsigned at, int side) const {
        const int a = ring[at % Capacity][side], b = ring[(at + 1) % Capacity][side];
        return a + (((b - a) * int(fraction >> 1)) >> 13);
    }
    static int Mono(const Ring &ring, unsigned at) {
        const auto *p = ring[at % Capacity];
        return (p[0] + p[1]) >> 3;
    }
    // How well the wave at both places agrees, -1 to 1
    static float Likeness(const Ring &ring, unsigned a, unsigned b, int stride) {
        std::int64_t both = 0, one = 1, two = 1;
        for (int i = 0; i < Match; i += stride) {
            const int x = Mono(ring, a + i), y = Mono(ring, b + i);
            both += x * y;
            one += x * x;
            two += y * y;
        }
        const float f = float(both), power = float(one) * float(two);
        return f * std::abs(f) / power;
    }
    void Decide(const Ring &ring, unsigned head) {
        hop = Hop;
        const int ahead = int(head - pos), behind = int(std::min(pos - origin, History));
        constexpr int Margin = Match + 2;
        // Positive: jump back. The sound that is left must last for a hop.
        int from = 0, to = -1;
        const bool starved = ahead < Hop + Fade + Margin;
        if (starved || drift >= Least + Reach / 2) {
            const int middle = std::max({int(drift), Least + Reach, starved ? Hop + Fade + Margin - ahead + Reach : 0});
            from = std::max(Least, middle - Reach);
            to = std::min(behind, middle + Reach);
        } else if (drift <= -(Least + Reach / 2)) {
            const int middle = std::min(int(drift), -(Least + Reach));
            from = std::max(-(ahead - Hop - Fade - Margin), middle - Reach);
            to = std::min(-Least, middle + Reach);
        }
        if (from > to || ahead < Margin)
            return;
        int best = from;
        float most = -2;
        for (int shift = from; shift <= to; shift += 4)
            if (const float x = Likeness(ring, pos, pos - shift, 4); x > most)
                most = x, best = shift;
        const int middle = best;
        most = -2;
        for (int shift = std::max(from, middle - 3); shift <= std::min(to, middle + 3); ++shift)
            if (const float x = Likeness(ring, pos, pos - shift, 2); x > most)
                most = x, best = shift;
        pos -= best;
        drift -= float(best);
        if (starved)
            drift = std::min(drift, 0.f);
        other = best;
        fade = Fade;
    }
};
} // namespace belle
