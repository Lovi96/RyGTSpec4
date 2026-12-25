// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// PERF-SGT-501: GT7 hears of a frame's end before the card is done with it, and what waits for the card then
// (ryty_gpu/gt7_late_frames.h).

#include <algorithm>
#include <cmath>
#include <numeric>
#include <vector>

#include <gtest/gtest.h>

#include "ryty_gpu/gt7_late_frames.h"

using Vulkan::Gt7LateFrames::Book;
using Vulkan::Gt7LateFrames::EvenPace;

namespace {

/// The game's submit thread takes a built frame and submits it.
void Submit(Book& book, bool early) {
    book.BeforeTake();
    book.Submits(early);
}

TEST(Gt7LateFrames, WithoutEarlyEndsNothingIsHeldBack) {
    Book book;
    u64 frame{};
    for (int i = 0; i < 3; ++i) {
        Submit(book, false);
        EXPECT_FALSE(book.TakeEarly());
        EXPECT_FALSE(book.Heard(&frame));
        EXPECT_FALSE(book.LastWasEarly());
        EXPECT_TRUE(book.BuilderMayGoOn());
    }
    EXPECT_EQ(book.TakeFrame(0), nullptr);
}

TEST(Gt7LateFrames, AFrameEndsEarlyOnlyOnce) {
    Book book;
    Submit(book, true);
    EXPECT_TRUE(book.TakeEarly());
    EXPECT_FALSE(book.TakeEarly());
}

TEST(Gt7LateFrames, TheFrameAfterTheNextWaitsForTheCard) {
    Book book;
    u64 first{};
    Submit(book, true);
    ASSERT_TRUE(book.TakeEarly());
    ASSERT_TRUE(book.Heard(&first));
    EXPECT_EQ(book.LastEnd(), 1u);
    EXPECT_FALSE(book.IsDone(1));
    book.Hold();
    // The next one was built already and goes to the card, but its builder has to wait with another.
    Submit(book, true);
    EXPECT_FALSE(book.BuilderMayGoOn());
    book.CardDone();
    EXPECT_TRUE(book.IsDone(1));
    EXPECT_FALSE(book.BuilderMayGoOn()); // not before the game has its memory back
    EXPECT_EQ(book.TakeFrame(1), &first);
    EXPECT_EQ(book.TakeFrame(1), nullptr);
    book.Complete();
    EXPECT_TRUE(book.BuilderMayGoOn());
}

TEST(Gt7LateFrames, WhatIsHeldBackAfterTheTakeDoesNotStopThatBuild) {
    Book book;
    u64 frame{};
    Submit(book, true);
    ASSERT_TRUE(book.TakeEarly());
    ASSERT_TRUE(book.Heard(&frame));
    book.Hold();
    EXPECT_TRUE(book.BuilderMayGoOn());
}

TEST(Gt7LateFrames, FramesFinishInTheirOrder) {
    Book book;
    u64 frames[3]{};
    for (u64 i = 0; i < 3; ++i) {
        Submit(book, true);
        if (i != 0) { // the submit thread first makes up for the frame before
            book.CardDone();
            ASSERT_TRUE(book.IsDone(i));
            EXPECT_EQ(book.TakeFrame(i), &frames[i - 1]);
            book.Complete();
        }
        ASSERT_TRUE(book.TakeEarly());
        ASSERT_TRUE(book.Heard(&frames[i]));
        EXPECT_EQ(book.LastEnd(), i + 1);
        EXPECT_FALSE(book.IsDone(i + 1));
        book.Hold();
    }
}

TEST(Gt7LateFrames, AnOrdinaryFrameAfterAnEarlyOneEndsWithTheCard) {
    Book book;
    u64 early{}, ordinary{};
    Submit(book, true);
    ASSERT_TRUE(book.TakeEarly());
    ASSERT_TRUE(book.Heard(&early));
    book.Hold();
    Submit(book, false); // the race is paused
    EXPECT_FALSE(book.TakeEarly());
    book.CardDone();
    EXPECT_EQ(book.TakeFrame(1), &early);
    book.Complete();
    EXPECT_FALSE(book.Heard(&ordinary));
    EXPECT_FALSE(book.LastWasEarly());
    Submit(book, false);
    EXPECT_TRUE(book.BuilderMayGoOn());
}

/// Two pictures on their way: each begins `way` after the last but one, the second `gap` behind the first. How long each took.
std::vector<double> Loop(double way, double gap, int pictures, bool even) {
    EvenPace pace;
    std::vector<double> begins{0, gap}, passed;
    pace.Began(way - gap);
    pace.Began(gap);
    for (int i = 0; i < pictures; ++i) {
        const double last = begins.back(), ready = std::max(last, begins[begins.size() - 2] + way);
        begins.push_back(even ? std::max(ready, last + pace.Least()) : ready);
        passed.push_back(begins.back() - last);
        pace.Began(passed.back());
    }
    return passed;
}

TEST(Gt7LateFrames, APairIsPulledApart) {
    // As it was in the race of 2026-12-24: nothing changes by itself.
    const auto pair = Loop(17.4, 5.1, 40, false);
    EXPECT_NEAR(std::abs(pair[39] - pair[38]), 7.2, 0.01);
    const auto even = Loop(17.4, 5.1, 40, true);
    for (size_t i = 6; i < even.size(); ++i) {
        EXPECT_NEAR(even[i], 8.7, 0.45) << i;
    }
    // And that costs less than one picture, once.
    EXPECT_LT(std::accumulate(even.begin(), even.end(), 0.0), std::accumulate(pair.begin(), pair.end(), 0.0) + 8.7);
}

TEST(Gt7LateFrames, ASingleLongPictureHoldsNothingBack) {
    EvenPace pace;
    for (int i = 0; i < 50; ++i) {
        pace.Began(8.7);
    }
    pace.Began(40);
    EXPECT_LT(pace.Least(), 8.7);
    pace.Began(8.7);
    EXPECT_LT(pace.Least(), 8.7);
}

TEST(Gt7LateFrames, FasterPicturesAreNotHeldBackForLong) {
    EvenPace pace;
    for (int i = 0; i < 50; ++i) {
        pace.Began(16);
    }
    int pictures = 0;
    for (; pace.Least() > 8 && pictures < 100; ++pictures) {
        pace.Began(std::max(8.0, pace.Least()));
    }
    EXPECT_LT(pictures, 25);
}

TEST(Gt7LateFrames, AfterAStopThePaceBeginsAnew) {
    EvenPace pace;
    EXPECT_EQ(pace.Least(), 0);
    pace.Began(9);
    EXPECT_EQ(pace.Least(), 0);
    pace.Began(9);
    EXPECT_NEAR(pace.Least(), 8.55, 0.001);
    pace.Began(500);
    EXPECT_EQ(pace.Least(), 0);
}

} // namespace
