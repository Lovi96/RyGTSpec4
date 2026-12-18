// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <vector>
#include <gtest/gtest.h>
#include "video_core/renderer_vulkan/occlusion_predication.h"

using Vulkan::GuestPredication;
using Vulkan::OcclusionQueryBook;
using Fill = OcclusionQueryBook::Fill;

namespace {
std::vector<OcclusionQueryBook::Flush> Take(OcclusionQueryBook& book) {
    std::vector<OcclusionQueryBook::Flush> out;
    book.TakePending(out);
    return out;
}
} // namespace

// GT Sport's headlight glares (Tokyo, a replay): begin, one point against the depth, end, for
// each light; the glares are drawn later under predication on each block.
TEST(OcclusionPredication, OneDrawPerQueryIsCountedByItsQuery) {
    OcclusionQueryBook book{8};
    book.Event(0x202a49240);
    EXPECT_EQ(book.CountDraw(true), 0u);
    book.Event(0x202a49248);
    book.Event(0x202a49340);
    EXPECT_EQ(book.CountDraw(true), 1u);
    book.Event(0x202a49348);

    EXPECT_TRUE(book.Find(0x202a49240).pending);
    const auto flushes = Take(book);
    ASSERT_EQ(flushes.size(), 2u);
    EXPECT_EQ(flushes[0].slot, 0u);
    EXPECT_EQ(flushes[0].fill, Fill::Query);
    EXPECT_TRUE(flushes[0].reset);
    EXPECT_EQ(flushes[1].fill, Fill::Query);

    const auto found = book.Find(0x202a49340);
    EXPECT_EQ(found.slot, 1u);
    EXPECT_FALSE(found.pending);
    EXPECT_FALSE(book.HasPending());
}

TEST(OcclusionPredication, AQueryWithoutCountedDrawsIsVisible) {
    OcclusionQueryBook book{4};
    book.Event(0x1000); // its draw may have been skipped: not known to count nothing
    book.Event(0x1008);
    const auto flushes = Take(book);
    ASSERT_EQ(flushes.size(), 1u);
    EXPECT_EQ(flushes[0].fill, Fill::Visible);
    EXPECT_FALSE(flushes[0].reset);
}

TEST(OcclusionPredication, WhatCannotBeCountedIsVisible) {
    OcclusionQueryBook book{8};
    book.Event(0x1000); // two draws: one Vulkan query cannot hold both
    EXPECT_EQ(book.CountDraw(true), 0u);
    EXPECT_EQ(book.CountDraw(true), OcclusionQueryBook::NoSlot);
    book.Event(0x1008);
    book.Event(0x2000); // a draw before the pool was reset
    EXPECT_EQ(book.CountDraw(false), OcclusionQueryBook::NoSlot);
    book.Event(0x2008);
    book.Event(0x3000); // a draw skipped without its pipeline
    book.Uncounted();
    book.Event(0x3008);
    book.Event(0x4000); // another query begun before this one's end
    EXPECT_EQ(book.CountDraw(true), 3u);
    book.Event(0x5000);
    EXPECT_EQ(book.CountDraw(true), 4u);
    book.Event(0x5008);

    const auto flushes = Take(book);
    ASSERT_EQ(flushes.size(), 5u);
    EXPECT_EQ(flushes[0].fill, Fill::Visible);
    EXPECT_TRUE(flushes[0].reset); // its query ran: it is reset all the same
    for (size_t i = 1; i < 3; ++i) {
        EXPECT_EQ(flushes[i].fill, Fill::Visible) << i;
        EXPECT_FALSE(flushes[i].reset) << i;
    }
    EXPECT_EQ(flushes[3].fill, Fill::Visible);
    EXPECT_TRUE(flushes[3].reset);
    EXPECT_EQ(flushes[4].fill, Fill::Query);
}

TEST(OcclusionPredication, UnknownAndOpenQueriesAreNotFound) {
    OcclusionQueryBook book{4};
    EXPECT_EQ(book.Find(0x1000).slot, OcclusionQueryBook::NoSlot);
    book.Event(0x1000);
    EXPECT_TRUE(book.IsOpen());
    EXPECT_EQ(book.Find(0x1000).slot, OcclusionQueryBook::NoSlot);
    book.Event(0x2008); // another block's end: not this query's
    EXPECT_TRUE(book.IsOpen());
    book.Event(0x1008);
    EXPECT_FALSE(book.IsOpen());
}

TEST(OcclusionPredication, SlotsComeBackOnlyOnceFlushed) {
    OcclusionQueryBook book{2};
    book.Event(0x1000);
    book.Event(0x1008);
    book.Event(0x2000);
    book.Event(0x2008);
    book.Event(0x3000); // both slots wait for their flush: not counted, not found
    EXPECT_FALSE(book.IsOpen());
    book.Event(0x3008);
    EXPECT_EQ(book.Find(0x3000).slot, OcclusionQueryBook::NoSlot);

    Take(book);
    book.Event(0x3000); // the oldest slot is used again; its old block is forgotten
    EXPECT_EQ(book.CountDraw(true), 0u);
    book.Event(0x3008);
    EXPECT_EQ(book.Find(0x1000).slot, OcclusionQueryBook::NoSlot);
    EXPECT_EQ(book.Find(0x2000).slot, 1u);
    EXPECT_EQ(book.Find(0x3000).slot, 0u);
    EXPECT_TRUE(book.Find(0x3000).pending);
}

TEST(OcclusionPredication, DecodesGnmSetZPassPredicationEnable) {
    // setZPassPredicationEnable(0x202a49240, hint wait, draw if visible), as GT Sport writes it.
    const auto on = GuestPredication::Decode(0x2a49240, 0x02 + 0x10000 + (1u << 8));
    EXPECT_EQ(on.address, 0x202a49240u);
    EXPECT_EQ(on.op, 1u);
    EXPECT_TRUE(on.draw_if_visible);
    EXPECT_FALSE(on.continued);
    const auto off = GuestPredication::Decode(0, 0); // setPredicationDisable
    EXPECT_EQ(off.op, 0u);
    const auto not_visible = GuestPredication::Decode(0x1000, 0x10000 | 0x80000000u);
    EXPECT_FALSE(not_visible.draw_if_visible);
    EXPECT_TRUE(not_visible.continued);
}
