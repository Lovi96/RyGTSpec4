// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GT7-317 (SHADGT_RACE_RATE): the arithmetic of a GT7 race with 30 to 240 pictures a second instead of
// the game's own 60, each of which shows a race step of its own, and of GT Sport's (FEAT-GTS-536). The hooks that
// need it are in race_rate_frames.inl and the games' own files beside it; nothing here knows a game, so
// tests/test_gt7_race_clock.cpp runs all of it.

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <optional>

#include "common/types.h"

namespace Gt7RaceRate {

/// GT7's own: 60 pictures a second, each with a race step and a tick of the race's clock.
constexpr u32 NormalRate = 60;
constexpr u32 LowestRate = 30;
constexpr u32 HighestRate = 240;

/// Times are in seconds.
constexpr double Tick = 1.0 / 60; ///< of the race's clock
/// GT7 also counts a race's time in whole 1/3000 s, and this many come with a tick.
constexpr u32 TickCounts = 50;

/// How many race steps of that length a tick has. GT7 gets this as a float, and works out each car's step
/// from it: its own, divided by them.
constexpr float StepsATick(double length) {
    return static_cast<float>(Tick / length);
}

/// What is left of a value that GT7 lets decay by a fixed share with each step, `share` with one of a tick.
inline float Decay(float share, double length) {
    return static_cast<float>(std::pow(static_cast<double>(share), length / Tick));
}

/// SHADGT_RACE_RATE: pictures a second at most, 30 to 240 (more counts as 240). 60 leaves the game alone, and
/// so does anything else.
inline u32 ParseRate(const char* text) {
    const long value = text ? std::strtol(text, nullptr, 10) : 0;
    return value < static_cast<long>(LowestRate) ? NormalRate : static_cast<u32>(std::min<long>(value, HighestRate));
}

/// How long the race's steps are: one for each picture, as long as the pictures are.
///
/// How long one is shown is known only when it is over, and following each of them would give the physics
/// steps that change all the time. So a step is as long as a picture at the wanted rate while they come at
/// that rate, else about as long as the last ones were, with a little for what the race is behind the clock
/// on the wall or ahead of it. Only a great change that lasts is taken over at once.
///
/// Every picture gets one update, and only one longer than the game's own step gets more, all of them equal:
/// the game moves much by a fixed share with each update (the throttle in a gear change, for one), so
/// pictures with one and with two would show it move by jumps.
///
/// The race's clock has ticks of 1/60 s, which lap times, rules and replays count. One comes with the end of
/// the update it falls into, and what that is late for is carried on (SinceTick).
class RacePace {
public:
    /// The shortest step: that of 240 pictures a second, and a little less for a race that is ahead of the
    /// clock on the wall. The game's own of 16.7 ms is the longest, so the physics never get one that has not
    /// been driven for hours.
    static constexpr double Least = 1.0 / 256;
    /// The most a picture adds: the race keeps its speed down to 15 pictures a second. After a longer stop it
    /// goes on from where it is.
    static constexpr double Most = 4 * Tick;

    void Start(u32 pictures_a_second) {
        *this = {};
        picture = 1.0 / pictures_a_second;
        ends_with_ticks = pictures_a_second % NormalRate == 0 || NormalRate % pictures_a_second == 0;
        last.fill(picture);
        base = picture;
        Plan(picture);
    }

    /// A picture begins, `passed` after the one before: how long the step of the next one is to be. An
    /// update takes the PC about `work`, and `in_time` says whether the last one was ready when the screen was.
    void Picture(double passed, double work, bool in_time) {
        if (!started) {
            started = true;
            passed = picture; // the one before belonged to another rate
        }
        passed = std::min(passed, Most);
        if (!taken) {
            // The race takes no steps, as behind the pause menu. The game goes on with its own 60 updates a
            // second, however long the pictures are, and later the race from where it is.
            owed = stands ? std::clamp(owed + passed - step, 0.0, Most) : 0;
            stands = true;
            off = false;
            last.fill(picture);
            base = picture;
            most = 1;
            Plan(Tick * (1 + std::floor(owed / Tick + Rounding)));
            return;
        }
        if (stands) {
            stands = false;
            owed = 0;
        }
        // Late updates say little about how long the next picture will be shown.
        const double expected = in_time ? passed : std::min(passed, std::max(picture, work));
        std::ranges::rotate(last, last.begin() + 1);
        last.back() = expected;
        owed = std::clamp(owed + passed - step, -2 * Most, 2 * Most);
        if (std::ranges::max(last) <= picture + 0.00002) {
            // Every picture is one equal step, but for a little where the race is off by more than a picture.
            // Less is not made up for: that cannot be seen, a step of another length can. At 120, 180 and 240
            // a second one can end with every tick, and the steps move there. So do those of 30, which are two of
            // the game's own to a picture: a little less brings them there, where a little more would take three.
            base = picture;
            off = std::abs(owed) > (off ? picture / Calm : picture);
            const double to_tick = std::round(since / picture) * picture - since;
            Plan(picture + std::clamp(ends_with_ticks && !off ? to_tick : owed, -picture / Calm, picture / Calm));
            return;
        }
        base += std::clamp(expected - base, -base / 4, base / 4) / Calm;
        const auto [shortest, longest] = std::minmax({last[1], last[2], last[3]});
        if (shortest > base * 1.2 || longest * 1.2 < base) {
            base = (last[1] + last[2] + last[3]) / 3;
        }
        Plan(base + owed / Calm);
    }

    /// An update begins. The length of its step.
    double Update() {
        if (updates == 0) {
            // As many as it takes for none to be longer than a tick. Near one or more whole ticks it keeps the
            // number it has had: pictures with one and with two in turns would show.
            const double least = std::ceil(left / Tick - Rounding);
            updates = most > least && left > 0.97 * Tick * (most - 1) ? most : std::max(1.0, least);
            most = updates;
        }
        update = left / updates;
        left = updates > 1 ? left - update : 0;
        --updates;
        return update;
    }

    /// The race took no step in the last picture. The next one is to come as with the game's own 60.
    bool StandsStill() const {
        return stands;
    }

    /// The picture has all its updates.
    bool Whole() const {
        return left == 0;
    }

    /// Whether the update goes on past a tick: a replay's frame is due within its step.
    bool PassesTick() const {
        return since + update > Tick + Rounding;
    }

    /// Whether a tick of the race's clock comes with the update's step.
    bool Ticks() const {
        return since + update >= Tick - Rounding;
    }

    /// A step ends. True: a tick of the race's clock with it. What it is late for is carried on, and no more
    /// than that: however many there are, no rounding adds up.
    bool Step() {
        taken = true;
        const bool tick = Ticks();
        since = AfterStep();
        return tick;
    }

    /// The time since the race's clock last ticked, or rather was due to.
    double SinceTick() const {
        return since;
    }

    /// The same in whole 1/3000 s.
    u32 Counts() const {
        return Counted(since);
    }

    /// By how many of them the update's step takes the race on, those of its tick among them. What does not fill
    /// one goes to a later step, so that all of them together are as many as the clock has.
    u32 StepCounts() const {
        return (Ticks() ? TickCounts : 0) + Counted(AfterStep()) - Counted(since);
    }

    /// How much of the update's step came after its tick.
    double PastTick() const {
        return since / update;
    }

private:
    static constexpr double Rounding = 1e-9;
    static constexpr double Calm = 16; ///< pictures over which a step takes on another length

    static u32 Counted(double time) {
        return static_cast<u32>(time * TickCounts / Tick + 0.001);
    }

    /// What `since` is once the update's step is done.
    double AfterStep() const {
        const double after = since + update;
        return !Ticks() ? after : after - Tick < Rounding ? 0 : after - Tick;
    }

    /// The next picture's step.
    void Plan(double length) {
        left = step = std::clamp(length, Least, Most);
        updates = 0;
        taken = false;
    }

    double picture = Tick; ///< at the wanted rate
    bool ends_with_ticks = true;
    bool started = false;
    std::array<double, 4> last{}; ///< how long the last pictures were
    double base = Tick; ///< how long they are about
    double since = 0;   ///< the race's clock was due to tick
    double owed = 0;    ///< what the race is behind the clock on the wall, or the pause menu
    double step = 0;    ///< the picture's
    double left = 0;    ///< of it, for further updates
    double updates = 0; ///< how many those are; 0: not known yet
    double most = 1;    ///< how many the picture has in all
    double update = 0;  ///< the update's step
    bool taken = false; ///< the race took the picture's step
    bool off = false;   ///< it makes up for more than a picture, at the wanted rate
    bool stands = false; ///< it took none in the last one
};

/// A frame of a replay shows the race as it was at a tick. That comes in the middle of a step, where the PC is
/// slower than the wanted rate, so what is recorded stands between the states before the step and after it.
/// Here `back` of the way from `after` to `before`.
inline float Between(float before, float after, float back) {
    const float way = before - after;
    // There is no in-between in a jump: an angle that starts anew, a car put back on the track.
    if (!(std::abs(way) <= std::max(0.5f, 0.1f * std::max(std::abs(before), std::abs(after))))) {
        return after;
    }
    return after + way * back;
}

/// The same for a rotation (a quaternion). One that turns too far in a step, such as a wheel's, stays as it is.
inline std::array<float, 4> Between(const std::array<float, 4>& before, const std::array<float, 4>& after, float back) {
    float same = 0;
    for (size_t i = 0; i < 4; ++i) {
        same += before[i] * after[i];
    }
    if (!(std::abs(same) > 0.9f && std::abs(same) < 1.1f)) {
        return after;
    }
    std::array<float, 4> turned{};
    float size = 0;
    for (size_t i = 0; i < 4; ++i) {
        turned[i] = after[i] + (std::copysign(1.0f, same) * before[i] - after[i]) * back;
        size += turned[i] * turned[i];
    }
    for (float& part : turned) {
        part /= std::sqrt(size);
    }
    return turned;
}

/// Whether the PC is fast enough. Every picture takes an update of its own. Where the updates fill all of the
/// time and still there are not many more pictures than the game's own 60, the race is better off with those,
/// which are even.
class KeepsUp {
public:
    /// The next race may try again.
    void Start() {
        *this = {};
    }
    /// An update ends, `passed` after the one before, and has worked for `work` of it. False: for three
    /// seconds in a row the PC was too slow.
    bool Update(double passed, double work, bool picture) {
        time += passed;
        busy += work;
        pictures += picture ? 1 : 0;
        if (time >= 1) {
            const bool few = pictures < NormalRate * 1.5 * time;
            bad_seconds = few && busy > 0.8 * time ? bad_seconds + 1 : 0;
            time = busy = pictures = 0;
        }
        return bad_seconds < 3;
    }

private:
    double time = 0;
    double busy = 0;
    double pictures = 0;
    u32 bad_seconds = 0;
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

/// How much of the race each picture stands for. The renderer leaves out the packets it had no time for,
/// and it moves smoke, spray and sparks on by a fixed 1/60 s per picture.
class PictureShares {
public:
    struct Share {
        double length; ///< of the race since the picture before; 0: it stood still
        u32 packets;   ///< since then
    };

    /// The update thread: packet number `packet` goes to the renderer, `raced` is the race's time in all.
    void Packet(u64 packet, double raced) {
        log[packet % log.size()].store(raced, std::memory_order_release);
    }

    /// The render thread has taken a packet. Nothing if it draws none for it: GT7 leaves a packet out
    /// that comes less than `divisor` after the last one drawn.
    std::optional<Share> Picture(u64 packet, u64 divisor) {
        if (packet - last_packet < divisor) {
            return std::nullopt;
        }
        const double raced = log[packet % log.size()].load(std::memory_order_acquire);
        // More than a few ticks are a stop, not a slow picture.
        const Share share{std::clamp(raced - last_raced, 0.0, 8 * Tick),
                          static_cast<u32>(std::clamp<u64>(packet - last_packet, 1, 16))};
        last_packet = packet;
        last_raced = raced;
        return share;
    }

private:
    std::array<std::atomic<double>, 64> log{};
    u64 last_packet = ~u64{0};
    double last_raced = 0;
};

/// FIX-GT7-906: how much of a frame a player goes on by with an update of a headset's race, and by what it multiplies the
/// length the game gives it for a whole frame's way. A ghost's length is the game's own 1.001/60 s (update +0x54), the
/// headset leaves it alone; a ghost has one update a step. A replay has 60 updates a second. Its length (+0x50) is the
/// step's, which can still be that of a race left before its finish: only the race's own steps set it back.
struct PlayerShares {
    float ticks = 1, steps = 1;
};
inline PlayerShares HeadsetPlayer(u32 rate, bool ghost) {
    if (rate == NormalRate) {
        return {};
    }
    const float steps = static_cast<float>(rate) / NormalRate;
    return ghost ? PlayerShares{.ticks = 1 / steps} : PlayerShares{.steps = steps};
}

} // namespace Gt7RaceRate
