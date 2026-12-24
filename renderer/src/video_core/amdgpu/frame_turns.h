// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <optional>
#include <utility>

#include "common/types.h"

namespace AmdGpu {

/// For a change that is measured in one run: the frames take turns by arm, a frame belongs to one arm as a whole.
/// The first three frames of a turn are not counted (the recorders still finish the turn before, and their memory
/// settles). One thread.
class FrameTurns {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr u32 MaxArms = 8;
    static constexpr u64 Settle = 3;

    struct Arm {
        double ms{};  ///< the counted frames' time
        u64 frames{}; ///< how many those are
        double Mean() const {
            return frames != 0 ? ms / double(frames) : 0.0;
        }
    };
    using Arms = std::array<Arm, MaxArms>;

    FrameTurns() = default;
    FrameTurns(u32 arms, u64 turn_) : count{arms}, turn{turn_} {}

    /// The frame with this number begins: its arm.
    u32 Begin(u64 frame, Clock::time_point now) {
        if (frame == last + 1 && last % turn >= Settle) {
            arms_[arm].ms += std::chrono::duration<double, std::milli>(now - at).count();
            ++arms_[arm].frames;
        }
        last = frame;
        at = now;
        arm = static_cast<u32>(frame / turn % count);
        return arm;
    }
    /// The arms since the last time, once every `period`.
    std::optional<Arms> Take(Clock::time_point now, Clock::duration period) {
        if (now - since < period) {
            return {};
        }
        const bool first = since == Clock::time_point{};
        since = now;
        auto taken = std::exchange(arms_, Arms{});
        if (first) {
            return {};
        }
        return taken;
    }

private:
    u32 count{1};
    u64 turn{16};
    u64 last{~u64{0} - 1};
    u32 arm{};
    Clock::time_point at{}, since{};
    Arms arms_{};
};

} // namespace AmdGpu