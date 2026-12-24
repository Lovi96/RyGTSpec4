// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include "video_core/renderer_vulkan/second_queue.h"

using Vulkan::QueueSwitch;
using Vulkan::SideWork;
using Vulkan::SideWrites;

// PERF-GT7-329: a switch that is not set follows the default, and 0 turns its queue off whatever that is.
TEST(QueueSwitch, NotSetIsTheDefaultAndZeroIsOff) {
    for (const bool by_default : {false, true}) {
        const char unset = by_default ? '1' : '0';
        EXPECT_EQ(QueueSwitch(nullptr, "012", by_default), unset);
        EXPECT_EQ(QueueSwitch("", "012", by_default), unset);
        EXPECT_EQ(QueueSwitch("0", "012", by_default), '0');
        EXPECT_EQ(QueueSwitch("0", "124", by_default), '0');
        EXPECT_EQ(QueueSwitch("1", "012", by_default), '1');
        EXPECT_EQ(QueueSwitch("2", "012", by_default), '2');
        EXPECT_EQ(QueueSwitch("4", "124", by_default), '4');
        EXPECT_EQ(QueueSwitch("4", "012", by_default), '0'); // the other queue's
        EXPECT_EQ(QueueSwitch("10", "012", by_default), '0');
    }
}

TEST(SideWork, ATickCountsOnlyOnceItsListIsDoneToo) {
    SideWork work;
    EXPECT_FALSE(work.Any());
    EXPECT_EQ(work.Reached(7, 0), 7u);

    work.Attach(10, 1);
    EXPECT_TRUE(work.Any());
    EXPECT_EQ(work.Reached(8, 0), 8u);  // not there yet: nothing changes
    EXPECT_EQ(work.Reached(10, 0), 9u); // the tick itself is held back
    EXPECT_EQ(work.Reached(14, 0), 9u); // and what comes after it
    EXPECT_EQ(work.Reached(14, 1), 14u);
    EXPECT_FALSE(work.Any());
}

TEST(SideWork, AListDoneBeforeItsTickHoldsNothingBack) {
    // (the second queue's counter may be read later than the main one's)
    SideWork work;
    work.Attach(10, 1);
    EXPECT_EQ(work.Reached(9, 1), 9u);
    EXPECT_EQ(work.Reached(12, 1), 12u);
}

TEST(SideWork, SeveralListsHoldBackAtTheOldestUnfinishedOne) {
    SideWork work;
    work.Attach(10, 1);
    work.Attach(10, 2);
    work.Attach(13, 3);
    EXPECT_EQ(work.Reached(20, 0), 9u);
    EXPECT_EQ(work.Reached(20, 1), 9u);
    EXPECT_EQ(work.Reached(20, 2), 12u);
    EXPECT_EQ(work.Reached(20, 3), 20u);
}

TEST(SideWork, NeedsNamesTheLastListUpToATick) {
    SideWork work;
    work.Attach(10, 1);
    work.Attach(12, 2);
    EXPECT_EQ(work.Needs(9), 0u);
    EXPECT_EQ(work.Needs(10), 1u);
    EXPECT_EQ(work.Needs(11), 1u);
    EXPECT_EQ(work.Needs(12), 2u);
    EXPECT_EQ(work.Reached(12, 1), 11u); // the first is done and forgotten
    EXPECT_EQ(work.Needs(11), 0u);
    EXPECT_EQ(work.Needs(30), 2u);
}

TEST(SideWrites, NamesTheLastListThatWritesInARange) {
    SideWrites writes;
    EXPECT_TRUE(writes.Empty());
    writes.Note(0x1000, 0x3000, 1);
    writes.Note(0x8000, 0x9000, 1);
    writes.Note(0x8000, 0x9000, 2); // the same range again
    EXPECT_EQ(writes.Over(0x0000, 0x1000), 0u); // touching is not over
    EXPECT_EQ(writes.Over(0x2fff, 0x4000), 1u);
    EXPECT_EQ(writes.Over(0x3000, 0x8000), 0u);
    EXPECT_EQ(writes.Over(0x0000, 0xffff), 2u);
}

TEST(SideWrites, LooksPastTheOpenList) {
    SideWrites writes;
    writes.Note(0x1000, 0x2000, 4);
    writes.Note(0x1800, 0x2800, 5);
    EXPECT_EQ(writes.Over(0x1800, 0x1900), 5u);
    EXPECT_EQ(writes.Over(0x1800, 0x1900, 5), 4u);
    EXPECT_EQ(writes.Over(0x2000, 0x2100, 5), 0u);
}

TEST(SideWrites, ForgetsTheListsThatAreDone) {
    SideWrites writes;
    writes.Note(0x1000, 0x2000, 1);
    writes.Note(0x3000, 0x4000, 2);
    writes.Forget(1);
    EXPECT_EQ(writes.Over(0x1000, 0x2000), 0u);
    EXPECT_EQ(writes.Over(0x3000, 0x4000), 2u);
    writes.Forget(2);
    EXPECT_TRUE(writes.Empty());
}

TEST(CardBusy, CountsWhatTwoSubmissionsShareOnce) {
    Vulkan::CardBusy busy;
    EXPECT_EQ(busy.Add(100, 200), 100u);
    EXPECT_EQ(busy.Add(180, 260), 60u);  // begun before the last one was through
    EXPECT_EQ(busy.Add(210, 250), 0u);   // inside it
    EXPECT_EQ(busy.Add(300, 330), 30u);  // after a gap
    EXPECT_EQ(busy.Add(330, 330), 0u);   // nothing in it
}
