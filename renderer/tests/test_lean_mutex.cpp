// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later
// PERF-SGT-302: Common::LeanMutex, the mutex whose unlock wakes a thread only when one waits.
#include <gtest/gtest.h>

#include <chrono>
#include <mutex>
#include <thread>
#include <vector>

#include "common/lean_mutex.h"

TEST(LeanMutex, TryLockFailsWhileHeldAndSucceedsAfter) {
    Common::LeanMutex mutex;
    ASSERT_TRUE(mutex.try_lock());
    bool other = true;
    std::thread([&] { other = mutex.try_lock(); }).join();
    EXPECT_FALSE(other);
    mutex.unlock();
    std::thread([&] {
        other = mutex.try_lock();
        if (other)
            mutex.unlock();
    }).join();
    EXPECT_TRUE(other);
}

TEST(LeanMutex, AWaiterIsWokenWhenTheHolderUnlocks) {
    Common::LeanMutex mutex;
    mutex.lock();
    bool done = false;
    std::thread waiter([&] {
        std::scoped_lock lock{mutex};
        done = true;
    });
    // Long enough for the waiter to stop spinning and wait on the address.
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    EXPECT_FALSE(done);
    mutex.unlock();
    waiter.join();
    EXPECT_TRUE(done);
}

TEST(LeanMutex, ContendedThreadsNeverOverlap) {
    Common::LeanMutex mutex;
    constexpr int Threads = 8;
    constexpr int Rounds = 50000;
    long long counter = 0; // not atomic: a lost update means two threads held the lock
    int inside = 0;
    bool overlapped = false;
    std::vector<std::thread> threads;
    for (int t = 0; t < Threads; ++t) {
        threads.emplace_back([&, t] {
            for (int i = 0; i < Rounds; ++i) {
                std::unique_lock lock{mutex};
                overlapped |= ++inside != 1;
                ++counter;
                if ((i + t) % 1000 == 0) {
                    std::this_thread::yield(); // sometimes long enough for others to wait
                }
                --inside;
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    EXPECT_FALSE(overlapped);
    EXPECT_EQ(counter, static_cast<long long>(Threads) * Rounds);
}
