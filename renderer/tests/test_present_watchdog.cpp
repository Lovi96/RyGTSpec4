// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <vector>
#include <gtest/gtest.h>
#include "video_core/renderer_vulkan/present_watchdog.h"

// FIX-SGT-481: when the present watchdog takes a long wait for GPU work for lost work.

namespace {
using namespace Vulkan;

constexpr s64 Second = 1'000'000'000;
constexpr s64 Start = 1000 * Second; // the steady clock when a test begins

/// The watchdog's ticks, one a second, over calls the test starts and ends.
struct Watchdog {
    explicit Watchdog(s64 limit) : check{limit} {}

    /// Ticks for `seconds`; the second (from now) in which work counted as lost, or 0.
    s64 Run(s64 seconds) {
        for (s64 second = 1; second <= seconds; ++second) {
            now += Second;
            if (check.Tick(calls, now)) {
                return second;
            }
        }
        return 0;
    }

    LostWorkCheck check;
    std::vector<WatchedCall> calls;
    s64 now = Start;
};

TEST(PresentWatchdog, WorkNotSubmittedIsNeverLost) {
    // The recorder stood still for 12 s and for 32 s with the GPU fine.
    Watchdog dog{10};
    dog.calls = {{dog.now, "not submitted", WatchedWork::NotSubmitted}};
    EXPECT_EQ(dog.Run(60), 0);
}

TEST(PresentWatchdog, SubmittedWorkIsLostAtTheLimit) {
    Watchdog dog{10};
    dog.calls = {{dog.now, "submitted", WatchedWork::Submitted}};
    EXPECT_EQ(dog.Run(60), 10);
    EXPECT_STREQ(dog.check.Wait().name, "submitted");
    EXPECT_EQ(dog.check.Seconds(), 10);
}

TEST(PresentWatchdog, TimeBeforeTheSubmissionDoesNotCount) {
    Watchdog dog{10};
    dog.calls = {{dog.now, "not submitted", WatchedWork::NotSubmitted}};
    EXPECT_EQ(dog.Run(9), 0);
    // Submitted now: the wait goes on with a watch of its own.
    dog.calls = {{dog.now, "submitted", WatchedWork::Submitted}};
    EXPECT_EQ(dog.Run(5), 0);
    // Never finished: lost 10 s after the submission.
    EXPECT_EQ(dog.Run(60), 5);
}

TEST(PresentWatchdog, LostWorkIsFoundBehindAnOlderWait) {
    // The oldest calls wait for a renderer thread and for the window; a later one waits for work
    // the GPU dropped.
    Watchdog dog{10};
    dog.calls = {{dog.now, "not submitted", WatchedWork::NotSubmitted},
                 {dog.now, "present", WatchedWork::Window},
                 {}};
    EXPECT_EQ(dog.Run(20), 0);
    dog.calls[2] = {dog.now, "submitted", WatchedWork::Submitted};
    EXPECT_EQ(dog.Run(60), 10);
    EXPECT_STREQ(dog.check.Wait().name, "submitted");
}

TEST(PresentWatchdog, WaitsThatEndAreNotAddedUp) {
    Watchdog dog{10};
    for (int i = 0; i < 5; ++i) {
        dog.calls = {{dog.now, "submitted", WatchedWork::Submitted}};
        EXPECT_EQ(dog.Run(9), 0);
    }
}

TEST(PresentWatchdog, WindowWaitsAreNeverLost) {
    Watchdog dog{10};
    dog.calls = {{dog.now, "present", WatchedWork::Window}};
    EXPECT_EQ(dog.Run(120), 0);
}

TEST(PresentWatchdog, NoLimit) {
    Watchdog dog{0};
    dog.calls = {{dog.now, "submitted", WatchedWork::Submitted}};
    EXPECT_EQ(dog.Run(600), 0);
}

TEST(PresentWatchdog, ADebuggerPauseIsOneTick) {
    Watchdog dog{10};
    dog.calls = {{dog.now, "submitted", WatchedWork::Submitted}};
    EXPECT_EQ(dog.Run(1), 0);
    dog.now += 300 * Second; // stopped in the debugger
    EXPECT_EQ(dog.Run(7), 0);
    EXPECT_NE(dog.Run(60), 0);
}

TEST(PresentWatchdog, OldestCall) {
    const std::vector<WatchedCall> calls = {{},
                                            {30, "present", WatchedWork::Window},
                                            {10, "not submitted", WatchedWork::NotSubmitted},
                                            {40, "submitted later", WatchedWork::Submitted},
                                            {20, "submitted", WatchedWork::Submitted}};
    EXPECT_STREQ(OldestCall(calls, false).name, "not submitted");
    EXPECT_STREQ(OldestCall(calls, true).name, "submitted");
    EXPECT_EQ(OldestCall({}, false).since, 0);
}

} // namespace
