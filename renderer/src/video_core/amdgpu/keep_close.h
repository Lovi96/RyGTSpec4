// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <chrono>
#include <utility>
#include <immintrin.h>

#include "common/types.h"

namespace AmdGpu {

/// PERF-SGT-488: keeps the thread that makes the jobs close to the recorders. A job holds about 3 KB until it is
/// recorded (its captures, the selection, the stages' user data). With one recorder at GT7's heaviest view the command
/// thread was up to 1,600 draws ahead, 5 MB of the 32 MB cache, and what it had made was no longer in a cache when the
/// recorder came to it: checking the draws faster made the frame longer.
///
/// It waits only while every recorder has enough to do, never for a recorder that does not move, and never long:
/// nothing can hang on it. One thread.
class KeepClose {
public:
    static constexpr std::chrono::microseconds Patience{300};

    struct Counts {
        u64 waits{};
        u64 gave_up{};
        double us{};
    };

    /// Before a job is made, with `queued` jobs queued so far. `left`: how many jobs the recorder with the fewest
    /// still has to do; asked only when it can have become `most`. Returns when that is less than `most`.
    template <typename Left>
    void Before(u64 queued, u32 most, Left&& left) {
        if (queued < next) {
            return;
        }
        u64 open = left();
        if (open >= most) {
            using Clock = std::chrono::steady_clock;
            const u64 until = most - most / 4;
            const auto from = Clock::now();
            auto at = from, moved = from;
            do {
                // About half the time those jobs take: each look takes the counts' lines from the recorders.
                for (u64 pauses = std::clamp<u64>((open - until) * 128, 64, 4096); pauses != 0; --pauses) {
                    _mm_pause();
                }
                const u64 before = std::exchange(open, left());
                at = Clock::now();
                if (open != before) {
                    moved = at;
                } else if (at - moved > Patience) { // busy with something long (a new pipeline, an upload)
                    ++counts.gave_up;
                    counts.us += std::chrono::duration<double, std::micro>(at - from).count();
                    next = queued + most;
                    return;
                }
            } while (open > until);
            ++counts.waits;
            counts.us += std::chrono::duration<double, std::micro>(at - from).count();
        }
        next = queued + (most - open);
    }
    /// Since the last call.
    Counts Take() {
        return std::exchange(counts, Counts{});
    }

private:
    u64 next{}; ///< the number of queued jobs at which to look again
    Counts counts{};
};

} // namespace AmdGpu