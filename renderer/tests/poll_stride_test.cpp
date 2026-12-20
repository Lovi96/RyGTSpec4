// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include "ryty_gpu/native/poll_stride.h"

namespace {
std::uint32_t DueCount(Native::PollStride& poll, std::uint32_t asks) {
    std::uint32_t due = 0;
    for (std::uint32_t i = 0; i < asks; ++i) {
        due += poll.Due() ? 1 : 0;
    }
    return due;
}
} // namespace

// PERF-SGT-337
TEST(PollStride, FirstAskIsDueThenOneInStride) {
    Native::PollStride poll{32};
    EXPECT_TRUE(poll.Due());
    EXPECT_EQ(DueCount(poll, 31), 0u);
    EXPECT_TRUE(poll.Due());
    EXPECT_EQ(DueCount(poll, 32 * 100 - 1), 99u);
}

TEST(PollStride, StrideOfOneIsEveryAskAsBefore) {
    Native::PollStride poll{1};
    EXPECT_EQ(DueCount(poll, 1000), 1000u);
    Native::PollStride none{0};
    EXPECT_EQ(DueCount(none, 1000), 1000u);
}

TEST(PollStride, SwitchValues) {
    using Native::ClockPollDraws;
    using Native::DefaultClockPollDraws;
    static_assert(ClockPollDraws(nullptr) == DefaultClockPollDraws);
    static_assert(ClockPollDraws("") == DefaultClockPollDraws);
    static_assert(ClockPollDraws("1") == 1);
    static_assert(ClockPollDraws("64") == 64);
    static_assert(ClockPollDraws("1024") == Native::MaxClockPollDraws);
    static_assert(ClockPollDraws("0") == DefaultClockPollDraws);
    static_assert(ClockPollDraws("1025") == DefaultClockPollDraws);
    static_assert(ClockPollDraws("99999999999999999999") == DefaultClockPollDraws);
    static_assert(ClockPollDraws("-4") == DefaultClockPollDraws);
    static_assert(ClockPollDraws("8 ") == DefaultClockPollDraws);
    SUCCEED();
}
