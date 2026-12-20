// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "common/diagnostics.h"

namespace {
std::atomic<int> g_on_reads{0};
std::atomic<int> g_off_reads{0};
std::atomic<int> g_raced_reads{0};

// Constant-initialized: usable before any dynamic initializer runs.
constinit Common::DiagSwitch g_on{[] {
    ++g_on_reads;
    return true;
}};
constinit Common::DiagSwitch g_off{[] {
    ++g_off_reads;
    return false;
}};
constinit Common::DiagSwitch g_raced{[] {
    ++g_raced_reads;
    return true;
}};
} // namespace

// PERF-SGT-367
TEST(DiagSwitch, ReadsAtTheFirstCheckOnly) {
    EXPECT_EQ(g_on_reads.load(), 0);
    for (int i = 0; i < 1000; ++i) {
        EXPECT_TRUE(g_on.On());
        EXPECT_FALSE(g_off.On());
    }
    EXPECT_EQ(g_on_reads.load(), 1);
    EXPECT_EQ(g_off_reads.load(), 1);
}

TEST(DiagSwitch, ThreadsCheckingFirstTogetherGetOneAnswer) {
    std::atomic<int> on{0};
    std::vector<std::jthread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < 1000; ++i) {
                on += g_raced.On() ? 1 : 0;
            }
        });
    }
    threads.clear();
    EXPECT_EQ(on.load(), 8 * 1000);
    EXPECT_GE(g_raced_reads.load(), 1);
    EXPECT_LE(g_raced_reads.load(), 8);
}
