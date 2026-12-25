// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GT7-317: a GT7 race with a step of its own for each picture keeps its time and moves evenly
// (ryty_gpu/gt7_race_clock.h).

#include <algorithm>
#include <bit>
#include <cmath>
#include <functional>
#include <limits>
#include <random>
#include <vector>

#include <gtest/gtest.h>

#include "ryty_gpu/gt7_race_clock.h"

using namespace Gt7RaceRate;

namespace {

constexpr double kMs = 0.001;

/// A race on a screen whose refresh waits for the picture, as the hooks run it.
struct Race {
    explicit Race(u32 pictures_a_second) : rate{pictures_a_second}, picture{1.0 / pictures_a_second} {
        pace.Start(rate);
    }

    /// The updates of a picture that takes the renderer `needs`. While the race stands still they take no step.
    /// With `work` an update takes the PC that long, and the next picture has to wait for them.
    void Picture(double needs, bool stands_still = false) {
        double shown = 0;
        u32 updates_now = 0;
        do {
            const double length = pace.Update();
            ASSERT_GT(length, 0) << rate;
            ++updates;
            ++updates_now;
            if (!stands_still) {
                Step(length);
                shown += length;
            }
        } while (!pace.Whole());
        EXPECT_LE(updates_now, 4u) << rate;
        // One update for a picture. Only one longer than the game's own step has more, all of the same length,
        // and one that is hardly shorter may keep the number the one before had.
        if (!stands_still) {
            EXPECT_GE(updates_now, static_cast<u32>(std::max(1.0, std::ceil(shown / Tick - 1e-6)))) << rate;
            EXPECT_LE(updates_now, 1 + static_cast<u32>(shown / (0.97 * Tick))) << rate;
            switches += updates_now != updates_before;
            updates_before = updates_now;
        }
        // The next picture begins once the renderer is ready, and no sooner than the wanted rate allows, or the
        // game's own where the race stands still.
        const double refresh = std::max(pace.StandsStill() ? Tick : picture, needs), done = work * updates_now;
        const double passed = std::max(refresh, done);
        if (!stands_still) {
            wall += passed;
            // This picture's step was chosen before it was known how long the one before it is shown.
            if (before != 0) {
                off.push_back(std::abs(shown - before));
                changes.push_back(std::abs(shown / shown_before - 1));
            }
            shown_before = shown;
        }
        before = stands_still ? 0 : passed;
        pace.Picture(passed, work, done <= refresh);
        ++pictures;
    }

    void Step(double length) {
        EXPECT_GE(length, RacePace::Least - 1e-9) << rate;
        EXPECT_LE(length, Tick + 1e-9) << rate; // the game's own
        shortest = std::min(shortest, length);
        const bool passes = pace.PassesTick();
        const bool ticking = pace.Ticks();
        const u32 counts = pace.StepCounts();
        const bool tick = pace.Step();
        raced += length;
        ticks += tick;
        counted += counts;
        // Lap times: all steps together count for as many 1/3000 s as the race's clock has.
        EXPECT_EQ(counted, ticks * TickCounts + pace.Counts()) << rate;
        // The game gets a step's by cutting off what a product has over a whole number (gt7_race_rate.inl).
        const float step = static_cast<float>(1.001 * length);
        EXPECT_EQ(static_cast<u32>(step * ((static_cast<float>(counts) + 0.5f) / step)), counts) << length;
        // The step a tick falls into ends with it or goes on past it, as was said before it began.
        EXPECT_EQ(ticking, tick) << rate;
        EXPECT_EQ(passes, tick && pace.SinceTick() > 0) << rate;
        EXPECT_GE(pace.SinceTick(), 0) << rate;
        // The game's clock and the time since its last tick say how long the race has run. (They are the more
        // exact ones: it is the sum of all steps here that gathers rounding.)
        EXPECT_NEAR(static_cast<double>(ticks) * Tick + pace.SinceTick(), raced, 1e-9 + raced * 1e-11) << rate;
        replay.Step(tick);
        if (replay.Due()) {
            ++frames;
            beside_a_tick += pace.SinceTick() != 0;
            // What is recorded is turned back to the tick, so the replay has the race every 1/60 s.
            const double at = raced - pace.PastTick() * length;
            EXPECT_NEAR(at, static_cast<double>(ticks) * Tick, 1e-9 + raced * 1e-11) << rate;
        }
    }

    static double Of(std::vector<double>& all, double share) {
        std::ranges::sort(all);
        return all.empty() ? 0 : all[std::min(all.size() - 1, static_cast<size_t>(share * static_cast<double>(all.size())))];
    }
    double Off(double share) {
        return Of(off, share);
    }

    u32 rate;
    double picture;
    double work = 0;
    RacePace pace;
    ReplayFrames replay;
    double raced = 0, wall = 0, before = 0, shortest = 1, shown_before = 1;
    u64 ticks = 0, frames = 0, updates = 0, pictures = 0;
    u64 counted = 0; ///< of 1/3000 s
    u64 switches = 0; ///< from pictures with one number of updates to pictures with another
    u32 updates_before = 1;
    u64 beside_a_tick = 0;   ///< replay frames whose tick came in the middle of a step
    std::vector<double> off;     ///< by how much each picture moved the race too far or not far enough, s
    std::vector<double> changes; ///< by what share of it each step differed from the one before
};

TEST(Gt7RaceRate, SixtyLeavesTheGameAlone) {
    for (const char* off :
         {static_cast<const char*>(nullptr), "", "0", "1", "29", "60", "-90", "on"}) {
        EXPECT_EQ(ParseRate(off), NormalRate) << (off ? off : "not set");
    }
    EXPECT_EQ(ParseRate("30"), LowestRate);
    EXPECT_EQ(ParseRate("45"), 45u);
    EXPECT_EQ(ParseRate("61"), 61u);
    EXPECT_EQ(ParseRate("90"), 90u);
    EXPECT_EQ(ParseRate("144"), 144u);
    EXPECT_EQ(ParseRate("240"), HighestRate);
    EXPECT_EQ(ParseRate("360"), HighestRate);
    EXPECT_EQ(ParseRate("99999999999999999999"), HighestRate);
}

// GT7 gets each step as a float of any length: no grid of thirds or whole parts of a second.
TEST(Gt7RaceRate, AStepIsAFloatOfAnyLength) {
    const float own = std::bit_cast<float>(0x3c88ab7cu); // the game's own step, 1.001/60 s
    EXPECT_EQ(StepsATick(Tick), 1.0f);
    EXPECT_EQ(StepsATick(1.0 / 120), 2.0f);
    std::mt19937_64 random{1};
    std::uniform_real_distribution<double> any{RacePace::Least, Tick};
    for (int i = 0; i < 100'000; ++i) {
        const double length = any(random);
        ASSERT_NEAR(own / StepsATick(length) / (1.001 * length), 1, 2e-7) << length;
    }
}

// 120, 180 and 240 pictures a second: one step each, all of the same length, and one ends with every tick.
TEST(Gt7RaceRate, AtAHeldRateThatFitsEveryPictureIsOneEqualStep) {
    for (const u32 rate : {60u, 120u, 180u, 240u}) {
        Race race{rate};
        for (int i = 0; i < 5000; ++i) {
            race.Picture(0);
        }
        EXPECT_EQ(race.updates, race.pictures) << rate;
        EXPECT_LT(race.Off(1), 1e-9) << rate;
        EXPECT_EQ(race.ticks, 5000u * 60 / rate) << rate;
        EXPECT_EQ(race.frames, race.ticks) << rate;
        EXPECT_EQ(race.beside_a_tick, 0u) << rate;
    }
}

// 30 pictures a second: two steps each, the game's own, and with each of them a tick.
TEST(Gt7RaceRate, ThirtyPicturesHaveTwoOfTheGamesOwnSteps) {
    Race race{30};
    for (int i = 0; i < 3000; ++i) {
        race.Picture(0);
    }
    EXPECT_EQ(race.updates, 6000u);
    EXPECT_EQ(race.ticks, 6000u);
    EXPECT_EQ(race.frames, 6000u);
    EXPECT_EQ(race.beside_a_tick, 0u);
    EXPECT_NEAR(race.shortest, Tick, 1e-9);
    EXPECT_LT(race.Off(1), 1e-9);
}

// A graphics card that does not reach them, or now and then more: the race keeps the time, evenly, and comes back
// to two steps.
TEST(Gt7RaceRate, FewerThanThirtyPicturesKeepTheTime) {
    for (const double around : {36.0, 45.0, 60.0}) {
        std::mt19937 random{9};
        std::normal_distribution<double> some{0, 0.8};
        Race race{30};
        for (int i = 0; i < 4000; ++i) {
            race.Picture(kMs * (around + some(random)));
        }
        EXPECT_NEAR(race.raced, race.wall, 60 * kMs) << around;
        EXPECT_EQ(race.frames, race.ticks) << around;
        EXPECT_LT(race.Off(0.95), 4 * kMs) << around;
        EXPECT_LT(race.switches, 40u) << around;
        for (int i = 0; i < 600; ++i) {
            race.Picture(0);
        }
        race.off.clear();
        const u64 updates = race.updates;
        for (int i = 0; i < 600; ++i) {
            race.Picture(0);
        }
        EXPECT_EQ(race.updates - updates, 1200u) << around;
        EXPECT_LT(race.Off(1), 1e-9) << around;
    }
}

TEST(Gt7RaceRate, NinetyPicturesAreEvenToo) {
    Race race{90};
    for (int i = 0; i < 4500; ++i) {
        race.Picture(0);
    }
    EXPECT_LT(race.Off(1), 1e-9);
    EXPECT_EQ(race.updates, 4500u);
    EXPECT_EQ(race.beside_a_tick, 1500u); // every other tick is in the middle of a picture
}

// Whatever is asked for, the race runs as fast as the clock on the wall, with a replay frame for every tick.
TEST(Gt7RaceRate, EveryRateKeepsTheTime) {
    for (u32 rate = LowestRate; rate <= HighestRate; ++rate) {
        Race race{rate};
        for (u32 i = 0; i < rate * 60; ++i) {
            race.Picture(0);
        }
        EXPECT_NEAR(race.raced, race.wall, 20 * kMs) << rate;
        EXPECT_EQ(race.frames, race.ticks) << rate;
        EXPECT_EQ(race.updates, race.pictures * (rate < NormalRate ? 2 : 1)) << rate;
        EXPECT_LT(race.Off(1), 1e-9) << rate;
    }
}

/// Pictures that take the renderer 9 to 14 ms, slowly changing, some a little more.
std::function<double()> SlowRenderer(std::mt19937& random) {
    return [&random, ms = 11.0]() mutable {
        ms += 0.15 * (11 - ms) + std::normal_distribution<double>{0, 0.35}(random);
        return kMs * (ms + std::exponential_distribution<double>{4}(random));
    };
}

// A renderer that does not reach the wanted rate: each picture still moves the race by about as much as it
// is shown (as near as the last pictures tell). Steps of a fixed 1/120 s would be off by up to 8 ms. From
// one step to the next their length hardly changes, for the sake of the physics.
TEST(Gt7RaceRate, ASlowRendererStillMovesTheRaceEvenly) {
    for (const u32 rate : {120u, 144u, 240u}) {
        std::mt19937 random{4};
        const auto needs = SlowRenderer(random);
        Race race{rate};
        for (int i = 0; i < 20'000; ++i) {
            race.Picture(needs());
        }
        EXPECT_NEAR(race.raced, race.wall, 40 * kMs) << rate;
        EXPECT_LT(race.Off(0.5), 0.4 * kMs) << rate;
        EXPECT_LT(race.Off(0.9), 1.0 * kMs) << rate;
        EXPECT_LT(race.Off(0.99), 1.8 * kMs) << rate;
        EXPECT_LT(Race::Of(race.changes, 0.5), 0.006) << rate;
        EXPECT_LT(Race::Of(race.changes, 0.95), 0.016) << rate;
        EXPECT_LT(Race::Of(race.changes, 0.999), 0.05) << rate;
        EXPECT_EQ(race.frames, race.ticks) << rate;
        EXPECT_GE(race.shortest, RacePace::Least - 1e-9) << rate;
    }
}

// Pictures that all take the same time, whatever it is, all move the race by that much. Down to 15 a second it
// keeps its speed.
TEST(Gt7RaceRate, AtEverySpeedThePicturesAreEven) {
    for (const u32 rate : {120u, 240u}) {
        for (u32 speed = 15; speed < rate - 1; ++speed) { // one less is so near that it counts as the rate
            Race race{rate};
            double ahead = 0;
            for (int i = 0; i < 3000; ++i) {
                if (i == 250) { // the first ones were expected at the wanted rate, and that is made up for
                    race.off.clear();
                    ahead = race.raced - race.wall;
                }
                race.Picture(1.0 / speed);
            }
            EXPECT_LT(race.Off(1), 0.01 * kMs) << speed;
            EXPECT_NEAR(race.raced - race.wall, ahead, 0.1 * kMs) << speed;
            EXPECT_EQ(race.frames, race.ticks) << speed;
        }
    }
}

// Around 60 pictures a second, where one update turns into two, the pictures do not have one and two in turns.
TEST(Gt7RaceRate, AroundSixtyThePicturesKeepTheirUpdates) {
    std::mt19937 random{3};
    std::normal_distribution<double> needs{1000.0 / 60, 0.4};
    Race race{120};
    for (int i = 0; i < 20'000; ++i) {
        race.Picture(kMs * needs(random));
    }
    EXPECT_LT(race.switches, 60u); // it was every third picture
    EXPECT_NEAR(race.raced, race.wall, 40 * kMs);
}

// The renderer falls from 140 pictures a second to 60 and comes back, again and again, with stops in between.
// The race keeps its speed, and the physics get no step longer than the game's own or shorter than at 240
// pictures a second, and none that differs from the one before by more than four times.
TEST(Gt7RaceRate, DropsBelowTheRateGiveThePhysicsNothingUnusual) {
    for (const u32 rate : {90u, 120u, 144u, 240u}) {
        std::mt19937 random{21};
        std::uniform_real_distribution<double> fast{6.5 * kMs, 7.9 * kMs}, slow{11 * kMs, 19 * kMs};
        RacePace pace;
        pace.Start(rate);
        double raced = 0, wall = 0, before = 0;
        for (int i = 0; i < 40'000; ++i) {
            const bool drop = i / 200 % 3 == 2, stop = i % 1100 == 1099;
            do {
                const double step = pace.Update();
                ASSERT_GE(step, RacePace::Least - 1e-9) << rate << ", picture " << i;
                ASSERT_LE(step, Tick + 1e-9) << rate << ", picture " << i;
                if (before != 0) {
                    ASSERT_LE(std::max(step / before, before / step), 4 + 1e-6) << rate << ", picture " << i;
                }
                before = step;
                raced += step;
                pace.Step();
            } while (!pace.Whole());
            const double passed = std::max(1.0 / rate, stop ? 0.08 : drop ? slow(random) : fast(random));
            wall += stop ? RacePace::Most : passed; // more than that is not made up for
            pace.Picture(passed, 3 * kMs, true);
        }
        EXPECT_NEAR(raced / wall, 1, 0.001) << rate;
    }
}

// One picture that takes far longer than the others is made up for bit by bit: the physics get no step that is
// much longer than the one before, and after a second the race is where it would have been.
TEST(Gt7RaceRate, AHitchIsMadeUpForGently) {
    for (const double usual : {8.0, 9.5}) { // at the wanted rate, and a little slower
        Race race{120};
        for (int i = 0; i < 300; ++i) {
            race.Picture(kMs * usual);
        }
        const double behind = race.wall - race.raced;
        race.changes.clear();
        race.Picture(kMs * 33);
        for (int i = 0; i < 120; ++i) {
            race.Picture(kMs * usual);
        }
        EXPECT_LT(Race::Of(race.changes, 1), 0.22) << usual;
        EXPECT_NEAR(race.wall - race.raced, behind, 5 * kMs) << usual;
    }
}

// After pictures that came late, every picture soon ends where a tick can end with one again.
TEST(Gt7RaceRate, LatePicturesDoNotLeaveItUneven) {
    for (const u32 rate : {120u, 240u}) {
        for (double late = 0.5; late < 30; late += 0.7) {
            Race race{rate};
            for (int i = 0; i < 50; ++i) {
                race.Picture(0);
            }
            race.Picture(race.picture + kMs * late);
            for (int i = 0; i < 200; ++i) {
                race.Picture(0);
            }
            race.off.clear();
            const u64 before = race.updates;
            for (int i = 0; i < 100; ++i) {
                race.Picture(0);
            }
            EXPECT_LT(race.Off(1), 1e-9) << rate << ", " << late << " ms late";
            EXPECT_EQ(race.updates - before, 100u) << rate << ", " << late << " ms late";
            EXPECT_NEAR(race.pace.SinceTick(), std::round(race.pace.SinceTick() / race.picture) * race.picture, 1e-9) << rate << ", " << late;
            EXPECT_NEAR(race.raced, race.wall, 12 * kMs) << rate << ", " << late << " ms late"; // cannot be seen
        }
    }
}

// Updates that take nearly all of a picture's time hold the rate, also after a picture that came late.
TEST(Gt7RaceRate, UpdatesThatJustFitHoldTheRate) {
    for (const double ms : {4.5, 6.0, 8.0}) {
        for (double late = 0.5; late < 20; late += 0.7) {
            Race race{120};
            race.work = kMs * ms;
            for (int i = 0; i < 50; ++i) {
                race.Picture(0);
            }
            race.Picture(race.picture + kMs * late);
            for (int i = 0; i < 60; ++i) {
                race.Picture(0);
            }
            race.off.clear();
            const u64 before = race.updates;
            const double wall = race.wall;
            for (int i = 0; i < 100; ++i) {
                race.Picture(0);
            }
            EXPECT_EQ(race.updates - before, 100u) << ms << ", " << late << " ms late";
            EXPECT_NEAR(race.wall - wall, 100 * race.picture, 1e-6) << ms << ", " << late << " ms late";
            EXPECT_LT(race.Off(1), 1e-9) << ms << ", " << late << " ms late";
        }
    }
    // Too slow for the rate, but the race keeps its time.
    Race race{120};
    race.work = 9.5 * kMs;
    for (int i = 0; i < 6000; ++i) {
        race.Picture(0);
    }
    EXPECT_NEAR(race.raced, race.wall, 40 * kMs);
    EXPECT_EQ(race.updates, race.pictures);
}

// Ticks that come late, with the end of the step they fall into, lose no time: lap times stay exact however long the
// race is, here an hour of pictures that never fit.
TEST(Gt7RaceRate, TicksWithinAStepLoseNoTime) {
    std::mt19937 random{8};
    const auto needs = SlowRenderer(random);
    Race race{120};
    for (int i = 0; i < 320'000; ++i) {
        race.Picture(needs());
    }
    EXPECT_GT(race.wall, 3500);
    EXPECT_GT(race.beside_a_tick, race.ticks * 9 / 10) << "the test has to have ticks within steps";
    EXPECT_NEAR(static_cast<double>(race.ticks) * Tick, race.raced, Tick);
    EXPECT_NEAR(race.raced, race.wall, 0.1);
    EXPECT_EQ(race.frames, race.ticks);
}

// What is left of a step beyond whole 1/3000 s is not lost: a lap takes as long at every rate, to the millisecond.
TEST(Gt7RaceRate, ALapTakesAsLongAtEveryRate) {
    std::mt19937_64 random{7};
    for (const u32 rate : {30u, 45u, 60u, 90u, 120u, 144u, 180u, 240u}) {
        Race race{rate};
        std::uniform_real_distribution<double> needs{0.6 / rate, 1.7 / rate};
        while (race.raced < 90) {
            race.Picture(needs(random));
        }
        EXPECT_NEAR(static_cast<double>(race.counted) / 3000, race.raced, 0.0004) << rate;
    }
    // The game's own step is a tick, and counts for all of it.
    RacePace own;
    own.Start(NormalRate);
    own.Update();
    EXPECT_EQ(own.StepCounts(), TickCounts);
}

TEST(Gt7RaceRate, AStopIsNotMadeUpFor) {
    Race race{120};
    for (int i = 0; i < 100; ++i) {
        race.Picture(0);
    }
    race.Picture(5); // loading
    const double raced = race.raced;
    for (int i = 0; i < 1200; ++i) { // ten seconds
        race.Picture(0);
    }
    EXPECT_NEAR(race.raced - raced, 10, 2 * RacePace::Most);
}

TEST(Gt7RaceRate, APauseChangesNothing) {
    Race race{120};
    for (int i = 0; i < 101; ++i) {
        race.Picture(0);
    }
    const double raced = race.raced, since = race.pace.SinceTick();
    for (int i = 0; i < 500; ++i) {
        race.Picture(kMs * (i % 7), true);
    }
    EXPECT_EQ(race.raced, raced);
    EXPECT_EQ(race.pace.SinceTick(), since);
    race.off.clear();
    for (int i = 0; i < 1200; ++i) {
        race.Picture(0);
    }
    EXPECT_NEAR(race.raced - raced, 10, 10 * kMs);
    EXPECT_LT(race.Off(0.95), 1e-9);
}

// Behind the pause menu the game has its own 60 updates a second, or what is held in the menu would repeat faster or
// slower: one for each picture, and more where a slow graphics card has fewer pictures.
TEST(Gt7RaceRate, InAPauseTheGameHasItsOwnUpdates) {
    for (const u32 rate : {30u, 90u, 120u, 240u}) {
        for (const double needs : {0.0, 25 * kMs, 45 * kMs}) {
            Race race{rate};
            for (int i = 0; i < 200; ++i) {
                race.Picture(needs);
            }
            EXPECT_FALSE(race.pace.StandsStill()) << rate;
            race.Picture(needs, true); // the first one is still the race's
            EXPECT_TRUE(race.pace.StandsStill()) << rate;
            int updates = 0;
            for (int i = 0; i < 300; ++i) {
                do {
                    EXPECT_NEAR(race.pace.Update(), Tick, 1e-9) << rate;
                    ++updates;
                } while (!race.pace.Whole());
                race.pace.Picture(std::max(needs, Tick), 0, true);
                EXPECT_TRUE(race.pace.StandsStill()) << rate;
            }
            EXPECT_NEAR(updates, 300 * std::max(needs, Tick) / Tick, 2) << rate << " " << needs;
            race.before = 0;
            race.Picture(needs);
            EXPECT_FALSE(race.pace.StandsStill()) << rate; // at once
        }
    }
}

// The pause menu can open and close between the updates of a long picture. The race goes on from where it is.
TEST(Gt7RaceRate, APauseInTheMiddleOfAPictureIsHarmless) {
    std::mt19937 random{12};
    std::bernoulli_distribution stands_still{0.3};
    for (const u32 rate : {90u, 120u, 240u}) {
        Race race{rate};
        for (int round = 0; round < 400; ++round) {
            for (int i = 0; i < 4; ++i) { // some of the updates take their step, some do not
                do {
                    const double length = race.pace.Update();
                    if (!stands_still(random)) {
                        race.Step(length);
                    }
                } while (!race.pace.Whole());
                race.pace.Picture(race.picture + kMs * (round % 40), 0, true);
            }
            for (int i = 0; i < 30; ++i) {
                race.Picture(0);
            }
            race.before = 0;
        }
        EXPECT_GE(race.shortest, RacePace::Least - 1e-9) << rate;
    }
}

// GT7 lets values decay by a fixed share with each of its steps. With shorter ones that has to be less, so
// that it takes as long.
TEST(Gt7RaceRate, WhatDecaysTakesAsLongAtEveryRate) {
    EXPECT_FLOAT_EQ(Decay(0.55f, Tick), 0.55f);
    for (const int steps : {2, 3, 4}) {
        for (const float share : {0.55f, 0.7f}) {
            double left = 1;
            for (int i = 0; i < steps; ++i) {
                left *= Decay(share, Tick / steps);
            }
            EXPECT_NEAR(left, share, 1e-6) << steps;
        }
    }
}

TEST(Gt7RaceRate, APcThatIsFastEnoughKeepsItsPictures) {
    KeepsUp keeps_up;
    keeps_up.Start();
    for (int i = 0; i < 5000; ++i) {
        ASSERT_TRUE(keeps_up.Update(8.3 * kMs, 4 * kMs, true));
    }
    for (int i = 0; i < 1000; ++i) { // few pictures, but it is the graphics card that needs the time
        ASSERT_TRUE(keeps_up.Update(25 * kMs, 5 * kMs, true));
    }
    for (int i = 0; i < 5; ++i) { // stops
        ASSERT_TRUE(keeps_up.Update(5, 5, true));
        for (int k = 0; k < 200; ++k) {
            ASSERT_TRUE(keeps_up.Update(8.3 * kMs, 4 * kMs, true));
        }
    }
}

TEST(Gt7RaceRate, ThreeSecondsOfUpdatesThatFillTheTimeEndIt) {
    KeepsUp keeps_up;
    keeps_up.Start();
    double ms = 0;
    while (keeps_up.Update(12 * kMs, 11.5 * kMs, true)) { // 83 pictures a second, all it can do
        ms += 12;
        ASSERT_LT(ms, 4000);
    }
    EXPECT_GE(ms, 2900);
    keeps_up.Start();
    EXPECT_TRUE(keeps_up.Update(12 * kMs, 11.5 * kMs, true));
}

TEST(Gt7RaceRate, AReplaysFrameStandsBetweenTwoStates) {
    EXPECT_FLOAT_EQ(Between(1.0f, 3.0f, 0), 3.0f);
    EXPECT_FLOAT_EQ(Between(1.0f, 3.0f, 1), 3.0f); // no: two at once is a jump for a number that small
    EXPECT_FLOAT_EQ(Between(0.2f, 0.4f, 0.25f), 0.35f);
    EXPECT_FLOAT_EQ(Between(980.0f, 981.0f, 0.5f), 980.5f);
    EXPECT_FLOAT_EQ(Between(-7000.0f, -7100.0f, 0.5f), -7050.0f);
    EXPECT_FLOAT_EQ(Between(6.28f, 0.01f, 0.5f), 0.01f); // an angle that starts anew
    const float none = std::numeric_limits<float>::quiet_NaN();
    EXPECT_FLOAT_EQ(Between(none, 0.5f, 0.5f), 0.5f);
    EXPECT_TRUE(std::isnan(Between(0.5f, none, 0.5f)));

    using Rotation = std::array<float, 4>;
    const auto about_y = [](double angle) {
        return Rotation{0, static_cast<float>(std::sin(angle / 2)), 0, static_cast<float>(std::cos(angle / 2))};
    };
    for (const float back : {0.0f, 0.3f, 1.0f}) {
        for (const float sign : {1.0f, -1.0f}) { // both signs stand for the same rotation
            Rotation before = about_y(1.0);
            for (float& part : before) {
                part *= sign;
            }
            const Rotation turned = Between(before, about_y(1.02), back), wanted = about_y(1.02 - 0.02 * back);
            for (size_t i = 0; i < 4; ++i) {
                EXPECT_NEAR(turned[i], wanted[i], 1e-6) << back << ", " << sign;
            }
        }
    }
    const Rotation wheel = Between(about_y(0.5), about_y(3.0), 0.5f); // turns too fast to tell which way
    EXPECT_EQ(wheel, about_y(3.0));
    EXPECT_EQ(Between(Rotation{}, Rotation{}, 0.5f), Rotation{}); // a place that is not used
}

TEST(Gt7RaceRate, TheRecorderSeesAPauseForItself) {
    ReplayFrames replay;
    for (int i = 1; i <= 7; ++i) {
        replay.Step(i % 2 == 0);
        EXPECT_EQ(replay.Due(), i % 2 == 0);
    }
    for (int i = 0; i < 100; ++i) {
        EXPECT_TRUE(replay.Due()); // no steps, as in the menus and while a replay plays
    }
    replay.Step(true);
    EXPECT_TRUE(replay.Due());
    replay.Step(false);
    EXPECT_FALSE(replay.Due());
}

// The pictures of a slow renderer stand for all the time in between.
TEST(Gt7RaceRate, PicturesShareOutAllOfTheTime) {
    std::mt19937 random{7};
    std::uniform_real_distribution<double> length{1.0 / 240, Tick};
    std::uniform_int_distribution<u64> skip{1, 4};
    PictureShares pictures;
    double raced = 0, shown = 0;
    u64 next = 1;
    for (u64 packet = 1; packet <= 5000; ++packet) {
        raced += length(random);
        pictures.Packet(packet, raced);
        if (packet < next) {
            continue;
        }
        const auto share = pictures.Picture(packet, 1);
        ASSERT_TRUE(share);
        shown += share->length;
        ASSERT_NEAR(shown, raced, 1e-9);
        next = packet + skip(random);
    }
}

TEST(Gt7RaceRate, APacketLeftOutCountsForTheNextPicture) {
    PictureShares pictures;
    pictures.Packet(10, 10 * Tick);
    ASSERT_TRUE(pictures.Picture(10, 2));
    pictures.Packet(11, 11 * Tick);
    EXPECT_FALSE(pictures.Picture(11, 2)); // GT7 at 30 fps draws every other one
    pictures.Packet(12, 12 * Tick);
    const auto share = pictures.Picture(12, 2);
    ASSERT_TRUE(share);
    EXPECT_DOUBLE_EQ(share->length, 2 * Tick);
    EXPECT_EQ(share->packets, 2u);
}

TEST(Gt7RaceRate, AStopIsNotALongPicture) {
    PictureShares pictures;
    pictures.Packet(1, Tick);
    ASSERT_TRUE(pictures.Picture(1, 1));
    pictures.Packet(2, Tick); // paused
    EXPECT_EQ(pictures.Picture(2, 1)->length, 0);
    pictures.Packet(900, 899 * Tick);
    const auto share = pictures.Picture(900, 1);
    ASSERT_TRUE(share);
    EXPECT_DOUBLE_EQ(share->length, 8 * Tick);
    EXPECT_EQ(share->packets, 16u);
}

} // namespace

// FIX-GT7-906: a headset's race has 90 steps a second. ryty_vr.cpp (RaceTicks) counts since the last tick in
// 1/(60 * rate) s; a replay gets a frame for each tick, turned back to it where the step went on past it.
TEST(Gt7RaceRate, AHeadsetsReplayHasSixtyFramesASecond) {
    constexpr u32 kRate = 90;
    ReplayFrames replay;
    u32 since = 0, frames = 0;
    bool passes = false;
    double now = 0, before = 0, last = 0;
    float past = 0;
    for (u32 step = 1; step <= 900; ++step) {
        if (passes) {
            before = now; // KeepCarsBefore
        }
        now = step / double(kRate);
        since = since % kRate + 60;
        const bool ticks = since >= kRate;
        since -= ticks ? kRate : 0;
        ASSERT_EQ(ticks && since > 0, passes) << step;
        if (ticks) {
            past = since / 60.0f;
        }
        passes = since + 60 > kRate;
        replay.Step(ticks);
        if (!replay.Due()) {
            continue;
        }
        ++frames;
        const double shown = now + (before - now) * past; // ReplayCar
        if (frames > 1) {
            EXPECT_NEAR(shown - last, 1.0 / 60, 1e-9) << step;
        }
        last = shown;
    }
    EXPECT_EQ(frames, 600u);
}

// FIX-GT7-906: frames a second times the way of a frame is the way of a second, for ghosts and replays.
TEST(Gt7RaceRate, AHeadsetsPlayersKeepTheirSpeed) {
    for (const u32 rate : {60u, 72u, 90u, 120u}) {
        const double step = 1.001 / rate;
        const PlayerShares ghost = HeadsetPlayer(rate, true); // an update a step, always the game's own length
        EXPECT_NEAR(rate * ghost.ticks * (1.001 / 60) * ghost.steps, 1.001, 1e-6) << rate;
        const PlayerShares replay = HeadsetPlayer(rate, false); // 60 updates a second, the length left by a race
        EXPECT_NEAR(60 * replay.ticks * step * replay.steps, 1.001, 1e-6) << rate;
    }
}
