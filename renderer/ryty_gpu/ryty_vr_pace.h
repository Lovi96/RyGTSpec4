// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <vector>

#include "common/types.h"

/// DIAG-GT7-877: the race's own clock (VideoOutDriver::VblankThread, one step a tick) against the headset's refreshes.
///
/// Nothing ties the two together: they slide past each other, and with them the moment at which a picture is finished against the one at
/// which the headset's thread looks for it. RYGT_TEST_PACE_LOG=1 (test builds) tells the phase, how it slides, how many ms before or after
/// their look the pictures are finished, and how many are late at which phase.
///
/// SHADGT_VR_LOCK_CLOCK=1 steers the clock to a fixed phase, by at most 30 us a tick: the slowest of the last pictures, but for a hundredth,
/// are finished a little before the look. Only the deadline of the next tick moves; a step stays as long as it is. (All times in ms.)
namespace Vulkan::RytyVr::Pace {

inline bool LockWanted() {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_VR_LOCK_CLOCK");
        return env && env[0] == '1';
    }();
    return on;
}
inline bool LogWanted() {
#ifdef RYGT_VR_DEV
    static const bool on = [] {
        const char* const env = std::getenv("RYGT_TEST_PACE_LOG");
        return env && env[0] == '1';
    }();
    return on;
#else
    return false;
#endif
}
inline bool On() {
    return LockWanted() || LogWanted();
}
inline double Ms(std::chrono::steady_clock::time_point at) {
    return std::chrono::duration<double, std::milli>(at.time_since_epoch()).count();
}
inline double Now() {
    return Ms(std::chrono::steady_clock::now());
}
/// Into -period/2 .. period/2.
inline double Wrapped(double ms, double period) {
    return ms - period * std::floor(ms / period + 0.5);
}

/// Between the timer's, the race's and the headset's threads.
struct Shared {
    std::atomic<double> tick{};                     ///< when the timer's last tick was due
    std::atomic<double> shift{}, shift_set{};       ///< how much later each tick is to come, and when that was last said
    std::atomic<double> shifted{};                  ///< all of it so far
    std::array<std::atomic<double>, 256> at_step{}; ///< `shifted` when the race took that step
};
inline Shared g_shared;

/// The timer's thread: a tick was due at `due`. How much more than a period the next one is to wait.
inline double Tick(double due) {
    if (!On()) return 0;
    g_shared.tick.store(due, std::memory_order_relaxed);
    if (!LockWanted() || due - g_shared.shift_set.load(std::memory_order_relaxed) > 200) return 0; // the headset's thread stands still
    const double shift = g_shared.shift.load(std::memory_order_relaxed);
    g_shared.shifted.store(g_shared.shifted.load(std::memory_order_relaxed) + shift, std::memory_order_relaxed);
    return shift;
}
/// The race takes its step number `step`.
inline void NoteStep(u64 step) {
    if (On()) g_shared.at_step[step % g_shared.at_step.size()].store(g_shared.shifted.load(std::memory_order_relaxed), std::memory_order_relaxed);
}

struct Finished {
    u64 steps = 0; ///< the picture's
    double ms = 0;
};

/// The headset's thread's.
class Keeper {
public:
    /// The headset's thread looks for finished pictures at `now`, for this refresh, `whole` after the one before. `display`: when it is shown,
    /// on the runtime's clock, from any beginning.
    void Look(u64 refresh, u64 whole, double now, double display, double length) {
        period = length;
        const double tick = g_shared.tick.load(std::memory_order_relaxed);
        phase = Phase(now - tick);
        for (u64 back = std::min<u64>(whole, 8); back-- > 0;) looks[(refresh - back) % looks.size()] = {refresh - back, now - double(back) * period, phase};
        if (tick != 0) {
            const double against = display - tick;
            if (slides) slid += Wrapped(against - slide_last, period);
            slide_last = against, slides = true;
            phase_sum += Wrapped(phase - phase_first, period), phase_least = std::min(phase_least, Wrapped(phase - phase_first, period));
            phase_most = std::max(phase_most, Wrapped(phase - phase_first, period));
            if (phase_count++ == 0) phase_first = phase, phase_sum = phase_least = phase_most = 0;
        }
        length_sum += period;
    }
    void Take(const std::vector<Finished>& finished) {
        pending.insert(pending.end(), finished.begin(), finished.end());
    }
    /// How long after the look of the refresh it was due at (its steps + `delay`) each picture was finished.
    void Judge(u64 refresh, s64 delay) {
        std::erase_if(pending, [&](const Finished& one) {
            const s64 due = s64(one.steps) + delay;
            if (due > s64(refresh)) return due > s64(refresh) + 32; // its look is still to come
            const LookAt& look = looks[size_t(due) % looks.size()];
            if (due < 0 || look.refresh != u64(due)) return true;
            const double after = one.ms - look.ms;
            const size_t bucket = size_t(std::ranges::upper_bound(kEdges, after) - kEdges.begin());
            ++buckets[bucket], ++all_buckets[bucket];
            const size_t part = std::min(size_t(look.phase / period * double(by_phase.size())), by_phase.size() - 1);
            ++by_phase[part][0], by_phase[part][1] += after > 0;
            if (after < 3 * period) { // not a stall
                last[count++ % last.size()] = after + double(delay) * period - g_shared.at_step[one.steps % g_shared.at_step.size()].load(std::memory_order_relaxed);
            }
            return true;
        });
    }
    /// Sets how much later the next ticks come. `before`: how long before the look the slowest picture is to be finished.
    /// The steering since a picture's step counts as if it had already been there for it: else the loop answers 3 s late, and swings.
    void Steer(s64 delay, double before) {
        const size_t n = std::min(count, last.size());
        double shift = 0;
        if (n >= 90) {
            std::array<double, kLast> sorted = last;
            const auto slowest = sorted.begin() + ptrdiff_t(n * 3 / 270);
            std::nth_element(sorted.begin(), slowest, sorted.begin() + ptrdiff_t(n), std::greater<>());
            off = Wrapped(*slowest - double(delay) * period + g_shared.shifted.load(std::memory_order_relaxed) + before, period);
            shift = std::clamp(-off * 0.01, -kMost, kMost);
        }
        Hold(shift);
    }
    void Hold(double shift = 0) {
        shift_sum += std::abs(shift), ++shift_count;
        g_shared.shift.store(shift, std::memory_order_relaxed);
        g_shared.shift_set.store(Now(), std::memory_order_relaxed);
    }
    /// No race in the headset.
    void Clear() {
        pending.clear();
        count = 0;
        slides = false;
        phase_count = 0;
        g_shared.shift.store(0, std::memory_order_relaxed);
    }

    void Report() {
        if (phase_count == 0) return;
        const double seconds = length_sum / 1000;
        std::fprintf(stderr, "[pace] the headset's look comes %.1f ms after the race clock's tick (%.1f to %.1f from there); in %.0f s they slid %+.2f ms against each other: %+.0f millionths%s\n",
                     Phase(phase_first + phase_sum / phase_count), phase_least, phase_most, seconds, slid, slid / length_sum * 1e6, LockWanted() ? "" : " (not steered)");
        if (LockWanted()) {
            std::fprintf(stderr, "[pace] steered by %.1f us a tick, %+.2f ms in all so far; %.2f ms from where it should be\n", shift_sum / std::max(shift_count, 1u) * 1000,
                         g_shared.shifted.load(std::memory_order_relaxed), off);
        }
        if (LogWanted()) {
            const auto line = [](const std::array<u64, kEdges.size() + 1>& from) {
                std::string text;
                for (size_t i = 0; i < from.size(); ++i) text += (i == kZero + 1 ? " | " : " ") + std::to_string(from[i]);
                return text;
            };
            std::fprintf(stderr, "[pace] pictures finished before | after the look they were due at, ms to -8 -4 -2 -1 0 | 1 2 3 5 8 more:%s; so far:%s\n", line(buckets).c_str(),
                         line(all_buckets).c_str());
            std::string text;
            for (const auto& [all, late] : by_phase) text += ' ' + std::to_string(late) + '/' + std::to_string(all);
            std::fprintf(stderr, "[pace] late/all so far by phase, 0 to %.1f ms in twelve:%s\n", period, text.c_str());
        }
        std::fflush(stderr);
        buckets = {};
        slid = length_sum = shift_sum = 0;
        phase_count = shift_count = 0;
    }

private:
    static constexpr size_t kLast = 270; ///< pictures, about 3 s
    static constexpr double kMost = 0.03;
    static constexpr std::array<double, 10> kEdges{-8, -4, -2, -1, 0, 1, 2, 3, 5, 8};
    static constexpr size_t kZero = 4;
    struct LookAt {
        u64 refresh = 0;
        double ms = 0, phase = 0;
    };
    double Phase(double ms) const { // into 0 .. period
        return std::clamp(ms - period * std::floor(ms / period), 0.0, period);
    }
    double period = 1000.0 / 90, phase = 0;
    std::array<LookAt, 64> looks{};
    std::vector<Finished> pending;
    std::array<double, kLast> last{}; ///< ms after the look, as if the delay were 0 and nothing steered
    size_t count = 0;
    double off = 0;
    std::array<u64, kEdges.size() + 1> buckets{}, all_buckets{};
    std::array<std::array<u64, 2>, 12> by_phase{};
    bool slides = false;
    double slide_last = 0, slid = 0, length_sum = 0;
    double phase_first = 0, phase_sum = 0, phase_least = 0, phase_most = 0;
    double shift_sum = 0;
    u32 phase_count = 0, shift_count = 0;
};

} // namespace Vulkan::RytyVr::Pace
