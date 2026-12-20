// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
#include <cstdint>
#include <cstdlib>

namespace Native {
// PERF-SGT-337: work that is due every few seconds was asked about at every draw, and each ask
// read the clock. Under Wine a clock read leaves the module for ntdll and the kernel's vDSO; at a
// GT7 race start (about 4000 draws a frame) five such reads a draw took 3 to 4 % of the recorder
// thread and as much of the thread that reads the game's commands, the two threads that limit
// the frame rate there. One ask in `stride` now looks at the clock, so the work starts at most
// that many draws later than before.

inline constexpr std::uint32_t DefaultClockPollDraws = 32;
inline constexpr std::uint32_t MaxClockPollDraws = 1024;

// SHADGT_CLOCK_POLL_DRAWS: 1 = every draw (as before), 2 to 1024 = one draw in that many; unset or
// anything else = the default.
constexpr std::uint32_t ClockPollDraws(const char* env) {
    if (!env || !*env) return DefaultClockPollDraws;
    std::uint32_t value = 0;
    for (const char* c = env; *c; ++c) {
        if (*c < '0' || *c > '9') return DefaultClockPollDraws;
        value = value * 10 + static_cast<std::uint32_t>(*c - '0');
        if (value > MaxClockPollDraws) return DefaultClockPollDraws;
    }
    return value != 0 ? value : DefaultClockPollDraws;
}

inline std::uint32_t ClockPollDraws() {
    static const std::uint32_t draws = ClockPollDraws(std::getenv("SHADGT_CLOCK_POLL_DRAWS"));
    return draws;
}

/// Says yes to the first ask and then to one ask in `stride`. One per site and per thread.
class PollStride {
public:
    constexpr explicit PollStride(std::uint32_t stride_) : stride{stride_ != 0 ? stride_ : 1} {}

    constexpr bool Due() {
        if (left != 0) {
            --left;
            return false;
        }
        left = stride - 1;
        return true;
    }

private:
    std::uint32_t stride;
    std::uint32_t left = 0;
};
} // namespace Native
