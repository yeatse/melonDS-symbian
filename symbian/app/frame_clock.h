// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>

namespace belle {
// Convert a device counter to relative microseconds. Take unsigned
// differences before scaling so wrap and descending counters both work.
class CounterClock {
    std::uint32_t last, frequency, fraction = 0;
    std::int64_t elapsed = 0;
    bool up;

public:
    CounterClock(std::uint32_t start, std::uint32_t hz, bool ascending)
        : last(start), frequency(hz), up(ascending) {}

    std::int64_t Sample(std::uint32_t tick) {
        const std::uint32_t delta = up ? tick - last : last - tick;
        last = tick;
        const std::uint64_t scaled = delta * 1000000ULL + fraction;
        elapsed += scaled / frequency;
        fraction = scaled % frequency;
        return elapsed;
    }
};

// Deadlines follow the emulated LCD (355 dots, six bus clocks each).
// Preserve sub-microsecond fractions and absorb short scheduling delays
// without dropping frames. A long suspension must not create a larger backlog.
class FrameClock {
    static constexpr std::uint32_t Hz = 33513982;
    static constexpr std::uint64_t Line = 355ULL * 6 * 1000000;
    static constexpr std::int64_t Period = 263 * Line / Hz;
    std::int64_t next;
    std::uint32_t fraction = 0;

public:
    explicit FrameClock(std::int64_t now) : next(now) {}

    void Reset(std::int64_t now) {
        next = now;
        fraction = 0;
    }

    std::uint32_t Delay(std::int64_t now, std::uint32_t lines) {
        const auto duration = lines == 263 ? Period : std::int64_t(lines * Line / Hz);
        fraction += lines == 263 ? (263 * Line) % Hz : (lines * Line) % Hz;
        next += duration;
        if (fraction >= Hz) {
            ++next;
            fraction -= Hz;
        }
        const auto remaining = next - now;
        if (remaining > duration + 1) {
            Reset(now);
            return 0;
        }
        // What was lost in a long pause is caught up only in part.
        if (remaining < -3 * Period)
            next = now - 3 * Period;
        return remaining > 0 ? std::uint32_t(remaining) : 0;
    }

    // RTimer::HighRes rounds up, starting at the next nanokernel
    // tick. Ask for whole ticks. A sub-tick lead carries to the next
    // deadline instead of busy waiting on a timer.
    static std::uint32_t Request(std::uint32_t delay, std::uint32_t tick) {
        return delay - delay % tick;
    }
};
} // namespace belle
