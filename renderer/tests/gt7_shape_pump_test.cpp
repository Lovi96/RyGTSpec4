// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>
#include "ryty_gpu/native/gt7_shape_pump.h"

namespace {

using namespace Native;

TEST(Gt7ShapePump, SwitchGivesTheBudgetAndZeroTurnsItOff) {
    EXPECT_EQ(ShapePumpBudgetMs(nullptr), DefaultShapePumpBudgetMs);
    EXPECT_EQ(ShapePumpBudgetMs(""), DefaultShapePumpBudgetMs);
    EXPECT_EQ(ShapePumpBudgetMs("0"), 0u);
    EXPECT_EQ(ShapePumpBudgetMs("1"), 1u);
    EXPECT_EQ(ShapePumpBudgetMs("12"), 12u);
    EXPECT_EQ(ShapePumpBudgetMs("13"), DefaultShapePumpBudgetMs);
    EXPECT_EQ(ShapePumpBudgetMs("4294967297"), DefaultShapePumpBudgetMs);
    EXPECT_EQ(ShapePumpBudgetMs("on"), DefaultShapePumpBudgetMs);
    EXPECT_EQ(ShapePumpBudgetMs("-1"), DefaultShapePumpBudgetMs);
}

TEST(Gt7ShapePump, WaitCountsOnlyWhileAFreshHookSeesItAndNotForEver) {
    EXPECT_TRUE(RenderWaitNow(true, 16, 0));
    EXPECT_TRUE(RenderWaitNow(true, RenderWaitFreshMs - 1, RenderWaitLimitMs - 1));
    EXPECT_FALSE(RenderWaitNow(false, 16, 0));
    EXPECT_FALSE(RenderWaitNow(true, RenderWaitFreshMs, 0));
    EXPECT_FALSE(RenderWaitNow(true, 16, RenderWaitLimitMs));
}

TEST(Gt7ShapePump, RunsAgainOnlyWithWorkLeftAndBudgetLeft) {
    // Requests wait, or a read is not finished yet.
    EXPECT_TRUE(ShapePumpAgain(0x00000001, 936, false, 0, 8));
    EXPECT_TRUE(ShapePumpAgain(0x01000000, 0, true, 7999, 8));
    EXPECT_TRUE(ShapePumpAgain(0x01010101, 90, true, 0, 8));
    // Nothing left: no waiting for a loader that has nothing to give back.
    EXPECT_FALSE(ShapePumpAgain(0x01010101, 0, false, 0, 8));
    // No active loader, the budget spent, or the switch off.
    EXPECT_FALSE(ShapePumpAgain(0, 936, true, 0, 8));
    EXPECT_FALSE(ShapePumpAgain(0x01010101, 936, true, 8000, 8));
    EXPECT_FALSE(ShapePumpAgain(0x01010101, 936, true, 0, 0));
}

} // namespace
