// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include "ryty_gpu/gts_replay_play.h"

namespace {

using namespace GtsReplayPlay;

// A replay as GAME-006's trace showed it in play (12-04): session open, phase 3, race type 0.
Fields Playing() {
    return Fields{.gate = 1, .requested = 0, .started = 0, .phase = 3, .type = 0, .paused = 0,
                  .frozen = 0};
}

TEST(GtsReplayPlay, PlaysWhenItsTimeRuns) {
    EXPECT_TRUE(TimeRuns(Playing()));
}

TEST(GtsReplayPlay, LoadingDoesNotPlay) {
    Fields f = Playing();
    f.frozen = 1;
    EXPECT_FALSE(TimeRuns(f));
}

TEST(GtsReplayPlay, PausedReplayDoesNotPlay) {
    Fields f = Playing();
    f.paused = 1;
    EXPECT_FALSE(TimeRuns(f));
}

TEST(GtsReplayPlay, ClosedSessionDoesNotPlay) {
    Fields f = Playing();
    f.gate = 0;
    EXPECT_FALSE(TimeRuns(f));
}

TEST(GtsReplayPlay, RaceIsLeftToGame006) {
    Fields requested = Playing();
    requested.requested = 1;
    EXPECT_FALSE(TimeRuns(requested));
    Fields started = Playing();
    started.started = 1;
    EXPECT_FALSE(TimeRuns(started));
}

TEST(GtsReplayPlay, PreRaceScreenDoesNotPlay) {
    Fields f = Playing();
    f.type = 3; // DEMO, the pre-race screen's session
    EXPECT_FALSE(TimeRuns(f));
}

TEST(GtsReplayPlay, OtherPhasesDoNotPlay) {
    for (int phase : {0, 1, 2}) {
        Fields f = Playing();
        f.phase = phase;
        EXPECT_FALSE(TimeRuns(f)) << "phase " << phase;
    }
}

TEST(GtsReplayPlay, UnreadFieldsNeverPlay) {
    Fields frozen = Playing();
    frozen.frozen = -1;
    EXPECT_FALSE(TimeRuns(frozen));
    Fields type = Playing();
    type.type = -1;
    EXPECT_FALSE(TimeRuns(type));
    EXPECT_FALSE(TimeRuns(Fields{}));
}

TEST(GtsReplayPlay, CountsAfterAQuarterSecond) {
    Counter counter;
    for (std::uint32_t i = 1; i < kFramesToPlay; ++i) {
        EXPECT_FALSE(counter.Note(true)) << "frame " << i;
    }
    EXPECT_TRUE(counter.Note(true));
    EXPECT_TRUE(counter.Note(true));
}

TEST(GtsReplayPlay, FlickerDuringLoadingDoesNotCount) {
    Counter counter;
    for (int round = 0; round < 10; ++round) {
        for (int i = 0; i < 3; ++i) {
            EXPECT_FALSE(counter.Note(true));
        }
        EXPECT_FALSE(counter.Note(false));
    }
}

TEST(GtsReplayPlay, StopsAtOnce) {
    Counter counter;
    for (std::uint32_t i = 0; i < kFramesToPlay + 5; ++i) {
        counter.Note(true);
    }
    EXPECT_FALSE(counter.Note(false));
    EXPECT_FALSE(counter.Note(true));
}

} // namespace
