// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later
// PERF-GT7-722: Common::RecorderMutex, the mutex its owner thread takes without a locked instruction.
#include <gtest/gtest.h>

#include <atomic>
#include <mutex>
#include <thread>
#include <vector>

#include "common/recorder_mutex.h"

#ifdef _WIN32
#include <windows.h>
#endif

void Common::RecorderMutex::FlushOthers() noexcept { // thread.cpp's, without what that file needs
#ifdef _WIN32
    FlushProcessWriteBuffers();
#endif
}

TEST(RecorderMutex, OwnerAndOthersNeverOverlap) {
    Common::RecorderMutex mutex;
    long long counter = 0; // not atomic: a lost update means two threads held the lock
    int inside = 0;
    bool overlapped = false;
    std::atomic<bool> stop{false};
    long long owners = 0;
    const auto hold = [&] {
        std::scoped_lock lock{mutex};
        overlapped |= ++inside != 1;
        {
            std::scoped_lock again{mutex}; // recursive
            ++counter;
        }
        --inside;
    };
    std::thread owner([&] {
        const Common::RecorderMutex::Owner own;
        while (!stop.load(std::memory_order_relaxed)) {
            hold();
            ++owners;
        }
    });
    constexpr int Threads = 3;
    constexpr int Rounds = 20000;
    std::vector<std::thread> threads;
    for (int t = 0; t < Threads; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < Rounds; ++i) {
                hold();
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    stop = true;
    owner.join();
    EXPECT_FALSE(overlapped);
    EXPECT_EQ(counter, owners + static_cast<long long>(Threads) * Rounds);
}

TEST(RecorderMutex, WorksWithoutAnOwner) {
    Common::RecorderMutex mutex;
    int counter = 0;
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < 10000; ++i) {
                std::scoped_lock lock{mutex};
                ++counter;
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    EXPECT_EQ(counter, 40000);
}
