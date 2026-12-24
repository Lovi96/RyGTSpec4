// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GT7-317 (SHADGT_RACE_RATE): the arithmetic of a GT7 race that takes more than its 60 steps a
// second. The hooks that need it are in gt7_race_rate.inl; nothing here knows the game, so
// tests/test_gt7_race_clock.cpp runs all of it.

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <optional>

#include "common/types.h"

namespace Gt7RaceRate {

/// GT7's own: one race step and one tick of the race's clock per vblank.
constexpr u32 NormalRate = 60;
constexpr u32 HighestRate = 240;

/// The seconds of a step as GT7 has them, 1.001/60 at 60 a second.
constexpr float StepSeconds(u32 rate) {
    return 1.001f / static_cast<float>(rate);
}

/// What SHADGT_RACE_RATE asks for.
struct Rate {
    u32 steps = NormalRate; ///< of the race, a second. 60 leaves the game alone.
    u32 pictures = 0;       ///< a second, at most. 0: one for every step.
};

/// SHADGT_RACE_RATE: pictures a second, 61 to 240 (more counts as 240). Anything else: 60.
///
/// The race takes 120, 180 or 240 steps for them, so that one ends with every tick of its clock. That is
/// when a replay gets its frames: with 90 steps a second they would be 11 and 22 ms apart, and its cars
/// would jitter. If one of these numbers is a multiple of the pictures, it is that one, and each picture
/// shows as many steps as the next: two of 180 for 90 pictures.
inline Rate ParseRate(const char* text) {
    const long value = text ? std::strtol(text, nullptr, 10) : 0;
    const u32 pictures = static_cast<u32>(std::clamp<long>(value, NormalRate, HighestRate));
    u32 steps = (pictures + NormalRate - 1) / NormalRate * NormalRate;
    for (u32 even = steps; even <= HighestRate; even += NormalRate) {
        if (even % pictures == 0) {
            steps = even;
            break;
        }
    }
    return {steps, pictures < steps ? pictures : 0};
}

/// Splits the race's clock over steps shorter than its ticks. The clock keeps ticks of 1/60 s, which
/// lap times, rules and replays count, so some steps give none; what moves by the clock also needs the
/// time since its last tick.
class StepClock {
public:
    struct Step {
        bool tick;    ///< the clock moves on by a tick with this step
        u32 since;    ///< then this much has passed since its last one, in 1/3000 s (a tick has 50)
        float length; ///< the next step's length, s
    };

    void Start(u32 steps_per_second) {
        rate = steps_per_second;
        since = rest = 0;
    }

    /// The last step ended with a tick, or there was none yet.
    bool AtTick() const {
        return since == 0;
    }

    /// How many steps there are to the end of the next tick.
    u32 ToTick() const {
        return (rate - since + NormalRate - 1) / NormalRate;
    }

    /// A step ends.
    Step Next() {
        // In units of 1/(60 * rate) s: a step has 60 of them, a tick has `rate`.
        since += NormalRate;
        const bool tick = since >= rate;
        if (tick) {
            since -= rate;
        }
        // The game also counts time in whole 1/3000 s, so the lengths are whole ones that leave
        // nothing out in the long run.
        rest = rest % rate + 3000;
        return {tick, since * 50 / rate, static_cast<float>(rest / rate) * (1.001f / 3000)};
    }

private:
    u32 rate = NormalRate;
    u32 since = 0;
    u32 rest = 0;
};

/// The race steps an update takes: one for each refresh since the update before. GT7 takes a single
/// step however many refreshes have passed, so whenever an update came late the race lost time.
///
/// An update never goes past a tick of the race's clock, though. The game knows no more than one in an
/// update, and a replay gets its frame after it, which would be off by the steps beyond the tick. What
/// is left over is for the next update.
class StepPlan {
public:
    void Start() {
        owed = lost = 0;
    }

    /// An update begins, `refreshes` after the one before, `to_tick` steps before the end of a tick.
    u32 Update(u64 refreshes, u32 to_tick, u32 rate) {
        const u64 due = owed + std::max<u64>(refreshes, 1);
        // A long stop is not made up: the race goes on from where it is, as it does without this.
        const u64 most = rate / 30;
        lost = due - std::min(due, most);
        const u64 steps = std::min<u64>(std::min(due, most), to_tick);
        owed = due - lost - steps;
        return static_cast<u32>(steps);
    }

    /// The refreshes the last update gave up on.
    u64 Lost() const {
        return lost;
    }

private:
    u64 owed = 0;
    u64 lost = 0;
};

/// Whether the PC keeps up with the steps. An update that comes late takes more of them, up to a whole
/// tick, and beyond that the race gets slower than the clock on the wall. More than 120 steps are too many
/// before that. They are there for more different pictures, and each update gives one: where many come
/// late, fewer steps give about as many pictures, and evener ones.
class RateGuard {
public:
    void Start() {
        seen = missed = updates = bad_seconds = 0;
    }
    /// An update came `refreshes` after the one before and gave up on `lost` of them. False: for three
    /// seconds in a row this rate has been too much. A single long stop does not count as that.
    bool Holds(u64 refreshes, u64 lost, u32 rate) {
        seen += refreshes;
        missed += lost;
        ++updates;
        if (seen >= rate) {
            const bool slow = missed * 20 > seen;
            const bool late = rate > 2 * NormalRate && updates * 10 < seen * 9;
            bad_seconds = slow || late ? bad_seconds + 1 : 0;
            seen = missed = updates = 0;
        }
        return bad_seconds < 3;
    }

private:
    u64 seen = 0;
    u64 missed = 0;
    u64 updates = 0;
    u32 bad_seconds = 0;
};

/// Which of the race's steps get a picture where there may be fewer pictures than steps. It goes by the
/// steps, not by a clock of its own: each picture then shows the race as much further on as it comes later.
class PictureLimit {
public:
    /// The race is `steps` on: is that far enough for the next picture?
    bool Due(u64 steps, u32 pictures) const {
        return steps * pictures >= next;
    }
    /// A picture begins there. The ones after a late one keep their distance, none is made up for.
    void Began(u64 steps, u32 rate, u32 pictures) {
        const u64 now = steps * pictures;
        next = (now >= next && now - next < pictures ? next : now) + rate;
    }

private:
    u64 next = 0; // in steps * pictures: a picture for every `rate` of them
};

/// Which updates the replay's recorder takes part in. It writes one frame each time, and a replay shows
/// 60 of them a second, so it gets as many as the race's clock has ticks.
class ReplayFrames {
public:
    /// A step of the race ends.
    void Step(bool tick) {
        ticks.fetch_add(tick ? 1 : 0, std::memory_order_relaxed);
        steps.fetch_add(1, std::memory_order_release);
    }

    /// The recorder's turn in an update, before or after its steps. False: no tick since the last one.
    bool Due() {
        const u64 now = steps.load(std::memory_order_acquire);
        const u64 now_ticks = ticks.load(std::memory_order_relaxed);
        // While the race stands still there are no steps, as the recorder can see for itself.
        const bool due = now == seen || now_ticks != recorded;
        seen = now;
        recorded = now_ticks;
        return due;
    }

private:
    std::atomic<u64> steps{0};
    std::atomic<u64> ticks{0};
    u64 seen = 0;
    u64 recorded = 0;
};

/// How much of the race each picture stands for. The renderer draws the newest packet the update made
/// and leaves out those it had no time for, and it moves smoke, spray and sparks on by a fixed 1/60 s
/// per picture.
class PictureSteps {
public:
    struct Share {
        u32 steps;   ///< race steps since the picture before
        u32 packets; ///< packets since then
    };

    /// The update thread: packet number `packet` goes to the renderer, `taken` race steps in all so far.
    void Packet(u64 packet, u64 taken) { log[packet % log.size()].store(taken, std::memory_order_release); }

    /// The render thread has taken a packet. Nothing if it draws none for it: GT7 leaves a packet out
    /// that comes less than `divisor` after the last one drawn.
    std::optional<Share> Picture(u64 packet, u64 divisor) {
        if (packet - last_packet < divisor) {
            return std::nullopt;
        }
        const u64 taken = log[packet % log.size()].load(std::memory_order_acquire);
        // More than a few steps are a stop, not a slow picture.
        const Share share{static_cast<u32>(std::clamp<u64>(taken - last_taken, 1, 16)),
                          static_cast<u32>(std::clamp<u64>(packet - last_packet, 1, 16))};
        last_packet = packet;
        last_taken = taken;
        return share;
    }

private:
    std::array<std::atomic<u64>, 64> log{};
    u64 last_packet = ~u64{0};
    u64 last_taken = 0;
};

} // namespace Gt7RaceRate
