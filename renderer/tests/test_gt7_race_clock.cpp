// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GT7-317: a GT7 race with more than 60 steps a second keeps its time
// (ryty_gpu/gt7_race_clock.h).

#include <algorithm>
#include <cmath>
#include <random>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "ryty_gpu/gt7_race_clock.h"

using namespace Gt7RaceRate;

namespace {

constexpr u32 kTick = 50; // of the race's clock, in 1/3000 s

/// A race's updates, as the hooks put them together.
struct Race {
    explicit Race(u32 steps_per_second) : rate{steps_per_second} {
        clock.Start(rate);
        plan.Start();
        guard.Start();
    }

    /// An update, so many refreshes after the one before. False: the PC does not keep up.
    bool Update(u64 refreshes) {
        const u32 due = plan.Update(refreshes, clock.ToTick(), rate);
        lost += plan.Lost();
        for (u32 i = 1; i <= due; ++i) {
            const bool tick = clock.Next().tick;
            ++steps;
            ticks += tick;
            past_a_tick += tick && i != due;
            replay.Step(tick);
        }
        if (replay.Due()) {
            ++frames;
            uneven += steps - frame_at != rate / NormalRate;
            frame_at = steps;
        }
        return guard.Holds(refreshes, plan.Lost(), rate);
    }

    u32 rate;
    StepClock clock;
    StepPlan plan;
    RateGuard guard;
    ReplayFrames replay;
    u64 steps = 0, ticks = 0, lost = 0;
    u64 past_a_tick = 0; ///< steps after a tick in the same update
    u64 frames = 0;      ///< of the replay
    u64 uneven = 0;      ///< those that are not a tick after the one before
    u64 frame_at = 0;
};

TEST(Gt7RaceRate, OnlyMoreThanSixtyTurnsItOn) {
    for (const char* off :
         {static_cast<const char*>(nullptr), "", "0", "1", "30", "60", "-90", "on"}) {
        EXPECT_EQ(ParseRate(off).steps, NormalRate) << (off ? off : "not set");
        EXPECT_EQ(ParseRate(off).pictures, 0u) << (off ? off : "not set");
    }
    const struct {
        const char* text;
        u32 steps, pictures;
    } rates[] = {{"61", 120, 61},  {"80", 240, 80},   {"90", 180, 90},  {"100", 120, 100}, {"120", 120, 0},
                 {"121", 180, 121}, {"144", 180, 144}, {"180", 180, 0},  {"240", 240, 0},   {"360", 240, 0},
                 {"99999999999999999999", 240, 0}};
    for (const auto& expected : rates) {
        const Rate rate = ParseRate(expected.text);
        EXPECT_EQ(rate.steps, expected.steps) << expected.text;
        EXPECT_EQ(rate.pictures, expected.pictures) << expected.text;
    }
}

// Whatever is asked for, every tick ends with a step.
TEST(Gt7RaceRate, EveryTickEndsWithAStep) {
    for (u32 asked = NormalRate + 1; asked <= HighestRate; ++asked) {
        const Rate rate = ParseRate(std::to_string(asked).c_str());
        EXPECT_EQ(rate.steps % NormalRate, 0u) << asked;
        EXPECT_LE(rate.steps, HighestRate) << asked;
        EXPECT_GE(rate.steps, asked);
        EXPECT_EQ(rate.pictures ? rate.pictures : rate.steps, asked);
        StepClock clock;
        clock.Start(rate.steps);
        EXPECT_TRUE(clock.AtTick());
        for (int i = 0; i < 1000; ++i) {
            const auto step = clock.Next();
            ASSERT_EQ(step.tick, step.since == 0) << asked;
            ASSERT_EQ(step.tick, clock.AtTick()) << asked;
        }
    }
}

TEST(Gt7RaceRate, AtSixtyEveryStepIsATick) {
    StepClock clock;
    clock.Start(NormalRate);
    for (int i = 0; i < 200; ++i) {
        const auto step = clock.Next();
        EXPECT_TRUE(step.tick);
        EXPECT_EQ(step.since, 0u);
        EXPECT_FLOAT_EQ(step.length, 1.001f / 60);
    }
}

// The race's clock, its ticks and the time since the last one together, says after every step
// exactly how much time the steps so far have taken.
TEST(Gt7RaceRate, TheClockFollowsTheSteps) {
    for (u32 rate = NormalRate; rate <= HighestRate; ++rate) {
        StepClock clock;
        clock.Start(rate);
        u64 ticks = 0;
        for (u64 steps = 1; steps <= 10'000; ++steps) {
            const auto step = clock.Next();
            ticks += step.tick;
            ASSERT_LT(step.since, kTick) << rate;
            ASSERT_EQ(ticks * kTick + step.since, steps * 3000 / rate)
                << rate << " Hz, step " << steps;
        }
    }
}

TEST(Gt7RaceRate, ASecondOfStepsHasSixtyTicks) {
    for (u32 rate = NormalRate; rate <= HighestRate; ++rate) {
        StepClock clock;
        clock.Start(rate);
        for (int second = 0; second < 50; ++second) {
            u32 ticks = 0, since = 0;
            for (u32 i = 0; i < rate; ++i) {
                const auto step = clock.Next();
                ticks += step.tick;
                since = step.since;
            }
            ASSERT_EQ(ticks, 60u) << rate;
            ASSERT_EQ(since, 0u) << rate;
        }
    }
}

// The physics get as much time as at 60 steps a second: 1.001 s for each second.
TEST(Gt7RaceRate, TheStepsAddUpToRealTime) {
    for (u32 rate = NormalRate; rate <= HighestRate; ++rate) {
        StepClock clock;
        clock.Start(rate);
        double sum = 0;
        for (u32 i = 0; i < rate * 60; ++i) {
            const float length = clock.Next().length;
            sum += length;
            // Whole 1/3000 s, the nearest below or above.
            ASSERT_NEAR(length * 3000 / 1.001, std::round(length * 3000 / 1.001), 1e-4) << rate;
            ASSERT_LT(std::abs(length - StepSeconds(rate)), 1.0f / 3000) << rate;
        }
        EXPECT_NEAR(sum, 60 * 1.001, 1e-4) << rate;
    }
}

TEST(Gt7RaceRate, StartBeginsANewTick) {
    StepClock clock;
    clock.Start(90);
    clock.Next();
    clock.Start(120);
    EXPECT_FALSE(clock.Next().tick);
    EXPECT_TRUE(clock.Next().tick);
}

TEST(Gt7RaceRate, ItKnowsTheStepsToTheNextTick) {
    for (u32 rate = NormalRate; rate <= HighestRate; ++rate) {
        StepClock clock;
        clock.Start(rate);
        for (int i = 0; i < 500; ++i) {
            StepClock ahead = clock;
            for (u32 left = clock.ToTick(); left > 1; --left) {
                ASSERT_FALSE(ahead.Next().tick) << rate;
            }
            ASSERT_TRUE(ahead.Next().tick) << rate;
            clock.Next();
        }
    }
}

TEST(Gt7RaceRate, ALateUpdateTakesTheStepsItMissed) {
    StepPlan plan;
    plan.Start();
    EXPECT_EQ(plan.Update(1, 2, 120), 1u);
    EXPECT_EQ(plan.Update(0, 1, 120), 1u); // the loop does not wait for refreshes: as the game does
    EXPECT_EQ(plan.Update(2, 2, 120), 2u);
    EXPECT_EQ(plan.Update(3, 2, 120), 2u); // the third is past the tick...
    EXPECT_EQ(plan.Update(1, 2, 120), 2u); // ...so the next update takes it
    EXPECT_EQ(plan.Update(1, 2, 120), 1u);
    EXPECT_EQ(plan.Lost(), 0u);
}

TEST(Gt7RaceRate, ALongStopIsNotMadeUp) {
    for (const u32 rate : {120u, 180u, 240u}) {
        const u32 tick = rate / NormalRate;
        StepPlan plan;
        plan.Start();
        EXPECT_EQ(plan.Update(5 * rate, tick, rate), tick);
        EXPECT_EQ(plan.Lost(), 5 * rate - 2 * tick); // two ticks count, one of them now...
        EXPECT_EQ(plan.Update(1, tick, rate), tick); // ...and the other with what follows
        EXPECT_EQ(plan.Lost(), 0u);
        EXPECT_EQ(plan.Update(1, tick, rate), std::min(tick, 2u));
        EXPECT_EQ(plan.Update(~u64{0} - rate, tick, rate), tick);
    }
}

// The update loop as the game has it: work, then wait until the refresh count is past the one it
// last saw. Work that takes longer than a refresh now and then used to cost the race that time, and
// put the replay's frames a step away from their ticks.
TEST(Gt7RaceRate, LateUpdatesChangeNeitherSpeedNorReplay) {
    for (const u32 rate : {120u, 180u, 240u}) {
        std::mt19937 random{rate};
        std::uniform_real_distribution<double> work{0.3, 1.8}; // in refreshes
        Race race{rate};
        double now = 0;
        u64 seen = 0, passed = 1, updates = 0;
        while (now < rate * 60.0) {
            race.Update(passed); // too many late ones for more than 120 steps, but nothing else suffers
            ++updates;
            now = std::max(now + work(random), static_cast<double>(seen + 1));
            const u64 refreshes = static_cast<u64>(now);
            passed = refreshes - seen;
            seen = refreshes;
        }
        EXPECT_NEAR(static_cast<double>(race.steps), now, 4) << rate;
        EXPECT_LT(updates, race.steps * 9 / 10) << "the test has to have late updates";
        EXPECT_EQ(race.lost, 0u) << rate;
        EXPECT_EQ(race.past_a_tick, 0u) << rate;
        EXPECT_EQ(race.frames, race.ticks) << rate;
        EXPECT_EQ(race.uneven, 0u) << rate;
    }
}

// Up to 120 steps every other update may be late, above that one now and then.
TEST(Gt7RaceRate, ARaceThePcKeepsUpWithHolds) {
    const struct {
        u32 rate;
        std::discrete_distribution<u64> late;
    } races[] = {{120, {0, 50, 50}}, {180, {0, 97, 2, 1}}, {240, {0, 97, 1, 1, 1}}};
    for (auto [rate, late] : races) {
        Race race{rate};
        std::mt19937 random{3};
        for (int i = 0; i < 100'000; ++i) {
            ASSERT_TRUE(race.Update(late(random))) << rate;
        }
        EXPECT_EQ(race.lost, 0u) << rate;
        EXPECT_EQ(race.uneven, 0u) << rate;
    }
}

TEST(Gt7RaceRate, AStopIsNotTooSlowAPc) {
    for (const u32 rate : {120u, 180u, 240u}) {
        Race race{rate};
        for (int stop = 0; stop < 20; ++stop) {
            ASSERT_TRUE(race.Update(5 * rate)); // five seconds of loading
            for (u32 i = 0; i < 2 * rate; ++i) {
                ASSERT_TRUE(race.Update(1));
            }
        }
        EXPECT_EQ(race.uneven, 0u);
    }
}

/// The refreshes until a race with an update for so many of them is found too much for the PC. 0: not in a minute.
u64 HoldsFor(u32 rate, u64 refreshes_each) {
    Race race{rate};
    for (u64 refreshes = refreshes_each; refreshes < 60 * rate; refreshes += refreshes_each) {
        if (!race.Update(refreshes_each)) {
            return refreshes;
        }
    }
    return 0;
}

TEST(Gt7RaceRate, ThreeSecondsOfSlowMotionEndIt) {
    for (const u32 rate : {120u, 180u, 240u}) {
        const u64 held = HoldsFor(rate, rate / 20); // 20 updates a second, of a tick at most
        EXPECT_GE(held, 3 * rate) << rate;
        EXPECT_LE(held, 3 * rate + rate / 10) << rate;
        EXPECT_EQ(HoldsFor(rate, 1), 0u) << rate;
    }
}

// Where the updates do not keep up with more than 120 steps, 120 show about as many pictures.
TEST(Gt7RaceRate, MoreStepsThanUpdatesEndToo) {
    EXPECT_NE(HoldsFor(240, 2), 0u);
    EXPECT_NE(HoldsFor(180, 2), 0u);
    EXPECT_EQ(HoldsFor(120, 2), 0u); // as few as the race has ticks, but it keeps its time
}

// A race of a minute gives a replay of a minute, 60 frames a second and all a tick apart, whether the
// recorder has its turn before the update's steps or after them.
TEST(Gt7RaceRate, AReplayHasAFrameForEveryTick) {
    for (const bool before : {false, true}) {
        for (const u32 rate : {60u, 120u, 180u, 240u}) {
            StepClock clock;
            clock.Start(rate);
            ReplayFrames replay;
            replay.Step(clock.Next().tick); // the race's start; the steps are counted from here
            replay.Due();
            u32 frames = 0, last = 0;
            const auto record = [&](u32 steps) {
                if (replay.Due()) {
                    EXPECT_TRUE(frames == 0 || steps - last == rate / NormalRate) << rate << " at step " << steps;
                    ++frames;
                    last = steps;
                }
            };
            for (u32 steps = 1; steps <= rate * 60; ++steps) {
                if (before && steps > 1) {
                    record(steps - 1);
                }
                replay.Step(clock.Next().tick);
                if (!before) {
                    record(steps);
                }
            }
            EXPECT_NEAR(frames, 3600, 1) << rate << (before ? " before" : " after");
        }
    }
}

TEST(Gt7RaceRate, TheRecorderSeesAPauseForItself) {
    StepClock clock;
    clock.Start(120);
    ReplayFrames replay;
    for (int i = 0; i < 7; ++i) {
        replay.Step(clock.Next().tick);
        replay.Due();
    }
    for (int i = 0; i < 100; ++i) {
        EXPECT_TRUE(replay.Due()); // no steps, as in the menus and while a replay plays
    }
    replay.Step(clock.Next().tick); // the eighth step gives the fourth tick
    EXPECT_TRUE(replay.Due());
    replay.Step(clock.Next().tick);
    EXPECT_FALSE(replay.Due());
}

/// The steps between the pictures of a race of `steps`, with a new packet for the renderer after each step.
std::vector<u64> Distances(const Rate& rate, u64 steps) {
    PictureLimit limit;
    std::vector<u64> distances;
    u64 last = 0;
    for (u64 now = 1; now <= steps; ++now) {
        if (limit.Due(now, rate.pictures)) {
            limit.Began(now, rate.steps, rate.pictures);
            distances.push_back(now - last);
            last = now;
        }
    }
    distances.erase(distances.begin()); // the first one waits for nothing
    return distances;
}

TEST(Gt7RaceRate, NinetyPicturesShowTwoStepsEach) {
    EXPECT_EQ(std::ranges::count(Distances(ParseRate("90"), 1800), 2u), 899);
    EXPECT_EQ(std::ranges::count(Distances(ParseRate("80"), 2400), 3u), 799);
}

TEST(Gt7RaceRate, ThereAreAsManyPicturesAsAskedFor) {
    for (u32 asked = NormalRate + 1; asked < HighestRate; ++asked) {
        const Rate rate = ParseRate(std::to_string(asked).c_str());
        if (rate.pictures == 0) {
            continue; // one for every step
        }
        const auto distances = Distances(rate, rate.steps * 20);
        EXPECT_NEAR(distances.size(), asked * 20, 1) << asked;
        const auto [least, most] = std::ranges::minmax(distances);
        EXPECT_LE(most - least, 1u) << asked;
    }
}

TEST(Gt7RaceRate, ALatePictureIsNotMadeUpFor) {
    PictureLimit limit;
    EXPECT_TRUE(limit.Due(1000, 90)); // the first one waits for nothing
    limit.Began(1000, 180, 90);
    EXPECT_FALSE(limit.Due(1001, 90));
    EXPECT_TRUE(limit.Due(1002, 90));
    limit.Began(1003, 180, 90); // a step late
    EXPECT_FALSE(limit.Due(1004, 90));
    EXPECT_TRUE(limit.Due(1005, 90));
    limit.Began(5000, 180, 90); // a stop
    EXPECT_FALSE(limit.Due(5001, 90));
    EXPECT_TRUE(limit.Due(5002, 90));
}

TEST(Gt7RaceRate, APicturePerPacketIsAStep) {
    PictureSteps pictures;
    for (u64 packet = 1; packet <= 300; ++packet) {
        pictures.Packet(packet, packet);
        const auto share = pictures.Picture(packet, 1);
        ASSERT_TRUE(share);
        EXPECT_EQ(share->steps, 1u);
        EXPECT_EQ(share->packets, packet == 1 ? 2u : 1u); // before the first there was none
    }
}

// The pictures of a slow renderer stand for all the steps in between, late updates' included.
TEST(Gt7RaceRate, PicturesShareOutAllSteps) {
    std::mt19937 random{7};
    std::uniform_int_distribution<u64> step{1, 2}, skip{1, 4};
    PictureSteps pictures;
    u64 taken = 0, next = 1, shown = 0;
    for (u64 packet = 1; packet <= 5000; ++packet) {
        taken += step(random);
        pictures.Packet(packet, taken);
        if (packet < next) {
            continue;
        }
        const auto share = pictures.Picture(packet, 1);
        ASSERT_TRUE(share);
        shown += share->steps;
        ASSERT_EQ(shown, taken);
        next = packet + skip(random);
    }
}

TEST(Gt7RaceRate, APacketLeftOutCountsForTheNextPicture) {
    PictureSteps pictures;
    pictures.Packet(10, 10);
    ASSERT_TRUE(pictures.Picture(10, 2));
    pictures.Packet(11, 11);
    EXPECT_FALSE(pictures.Picture(11, 2)); // GT7 at 30 fps draws every other one
    pictures.Packet(12, 12);
    const auto share = pictures.Picture(12, 2);
    ASSERT_TRUE(share);
    EXPECT_EQ(share->steps, 2u);
    EXPECT_EQ(share->packets, 2u);
}

TEST(Gt7RaceRate, AStopIsNotALongPicture) {
    PictureSteps pictures;
    pictures.Packet(1, 1);
    ASSERT_TRUE(pictures.Picture(1, 1));
    pictures.Packet(2, 1); // paused: no step
    EXPECT_EQ(pictures.Picture(2, 1)->steps, 1u);
    pictures.Packet(900, 899);
    const auto share = pictures.Picture(900, 1);
    ASSERT_TRUE(share);
    EXPECT_EQ(share->steps, 16u);
    EXPECT_EQ(share->packets, 16u);
}

} // namespace
