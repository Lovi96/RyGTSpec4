// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include "video_core/renderer_vulkan/frame_pages.h"

using Vulkan::FramePages;
using Run = FramePages::Run;
using Runs = std::vector<Run>;

namespace {
constexpr u64 Page = FramePages::PageBytes;
constexpr u64 Size = u64{16} << 20;
} // namespace

TEST(FramePages, APageIsCopiedOnceAnEpoch) {
    FramePages pages{Size};
    EXPECT_TRUE(pages.Read(5 * Page + 16, 64, 1));
    EXPECT_EQ(pages.Due(), (Runs{{5, 6}}));
    EXPECT_EQ(pages.DuePages(), 1u);
    pages.ClearDue();

    EXPECT_TRUE(pages.Read(5 * Page + 1024, 256, 1));
    EXPECT_TRUE(pages.Due().empty());

    EXPECT_TRUE(pages.Read(5 * Page, 16, 2)); // the game may have written since
    EXPECT_EQ(pages.Due(), (Runs{{5, 6}}));
}

TEST(FramePages, WhatIsDueIsNotAskedTwice) {
    FramePages pages{Size};
    EXPECT_TRUE(pages.Read(0, 2 * Page, 1));
    EXPECT_TRUE(pages.Read(Page, 2 * Page, 1)); // (not handed over yet)
    EXPECT_EQ(pages.Due(), (Runs{{0, 3}}));
    EXPECT_EQ(pages.DuePages(), 3u);
}

TEST(FramePages, NeighboursGoTogetherAndOthersApart) {
    FramePages pages{Size};
    EXPECT_TRUE(pages.Read(10 * Page, Page, 1));
    EXPECT_TRUE(pages.Read(11 * Page, 3 * Page, 1));
    EXPECT_TRUE(pages.Read(40 * Page, 1, 1));
    EXPECT_TRUE(pages.Read(9 * Page, 1, 1)); // before a run: one of its own
    EXPECT_EQ(pages.Due(), (Runs{{10, 14}, {40, 41}, {9, 10}}));
    EXPECT_EQ(pages.DuePages(), 6u);
}

TEST(FramePages, ARangeEndsWithItsLastByte) {
    FramePages pages{Size};
    EXPECT_TRUE(pages.Read(3 * Page, Page, 1));
    EXPECT_EQ(pages.Due(), (Runs{{3, 4}}));
    EXPECT_TRUE(pages.Read(3 * Page + Page - 1, 2, 1));
    EXPECT_EQ(pages.Due(), (Runs{{3, 5}}));
}

TEST(FramePages, AcrossTheWordsOfTheTable) {
    FramePages pages{Size};
    EXPECT_TRUE(pages.Read(60 * Page, 140 * Page, 1)); // pages 60 to 199: four words
    EXPECT_EQ(pages.Due(), (Runs{{60, 200}}));
    pages.ClearDue();
    EXPECT_TRUE(pages.Read(63 * Page, 2 * Page, 1));
    EXPECT_TRUE(pages.Read(127 * Page, 70 * Page, 1));
    EXPECT_TRUE(pages.Due().empty());
    EXPECT_TRUE(pages.Read(59 * Page, 2 * Page, 1));
    EXPECT_TRUE(pages.Read(199 * Page, 2 * Page, 1));
    EXPECT_EQ(pages.Due(), (Runs{{59, 60}, {200, 201}}));
    pages.ClearDue();
    EXPECT_TRUE(pages.Read(60 * Page, 140 * Page, 2)); // a new epoch forgets all four
    EXPECT_EQ(pages.DuePages(), 140u);
}

TEST(FramePages, WhatTheGpuWroteIsReadInTheMemoryItself) {
    FramePages pages{Size};
    pages.BeginFrame(100);
    EXPECT_TRUE(pages.Read(20 * Page, 4 * Page, 1));
    pages.ClearDue();

    pages.Written(21 * Page + 512, 16); // after it was copied, in the same epoch
    EXPECT_FALSE(pages.Read(21 * Page, 64, 1));
    EXPECT_FALSE(pages.Read(20 * Page, 4 * Page, 1)); // a part is enough
    EXPECT_TRUE(pages.Due().empty());                 // and then none of it is copied
    EXPECT_TRUE(pages.Read(20 * Page, Page, 1));
    EXPECT_TRUE(pages.Read(22 * Page, 2 * Page, 1));
    EXPECT_TRUE(pages.Due().empty());

    for (u64 frame = 101; frame < 100 + FramePages::WrittenFrames; ++frame) {
        pages.BeginFrame(frame);
        EXPECT_FALSE(pages.Read(21 * Page, 64, u32(frame))) << frame;
    }
    pages.BeginFrame(100 + FramePages::WrittenFrames);
    EXPECT_TRUE(pages.Read(21 * Page, 64, 900));
    EXPECT_EQ(pages.Due(), (Runs{{21, 22}}));
}

TEST(FramePages, AWriteOverSeveralPagesHoldsAllOfThem) {
    FramePages pages{Size};
    pages.BeginFrame(7);
    pages.Written(63 * Page + 4000, 200); // over the edge of a page and of a word
    EXPECT_FALSE(pages.Read(63 * Page, 16, 1));
    EXPECT_FALSE(pages.Read(64 * Page, 16, 1));
    EXPECT_TRUE(pages.Read(62 * Page, Page, 1));
    EXPECT_TRUE(pages.Read(65 * Page, 16, 1));
}