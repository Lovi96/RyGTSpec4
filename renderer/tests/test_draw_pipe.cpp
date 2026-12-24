// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <atomic>
#include <chrono>
#include <semaphore>
#include <thread>
#include <random>
#include <utility>
#include <vector>
#include <gtest/gtest.h>

#include "common/logging/log.h"
#include "common/thread.h"
#include "video_core/amdgpu/draw_pipe.h"
#include "video_core/amdgpu/regs_delta.h"
#include "video_core/buffer_cache/direct_memory.h"

namespace {

constexpr u32 NumDwords = 0xD000; // the size of AmdGpu::Regs
using Delta = AmdGpu::RegsDelta<NumDwords>;

} // namespace

TEST(RegsDelta, ReproducesTheRegisterFileFromItsWrittenBlocks) {
    std::vector<u32> frontend(NumDwords, 0);
    std::vector<u32> recorder(NumDwords, 0);
    Delta delta;
    std::mt19937 rng{1234};
    for (int draw = 0; draw < 2000; ++draw) {
        // A few register writes of a few dwords, as SET_CONTEXT_REG / SET_SH_REG make them.
        const int writes = int(rng() % 12);
        for (int w = 0; w < writes; ++w) {
            const u32 count = 1 + rng() % 20;
            const u32 first = rng() % (NumDwords - count);
            for (u32 i = 0; i < count; ++i) {
                frontend[first + i] = rng();
            }
            delta.Mark(first, count);
        }
        std::vector<u32> packet;
        delta.Collect(std::span<const u32, NumDwords>{frontend.data(), NumDwords}, packet);
        EXPECT_FALSE(delta.Any());
        Delta::Apply(packet, std::span<u32, NumDwords>{recorder.data(), NumDwords});
        ASSERT_EQ(frontend, recorder) << "after draw " << draw;
    }
}

TEST(RegsDelta, SendsOnlyTheWrittenBlocks) {
    std::vector<u32> regs(NumDwords, 7);
    Delta delta;
    delta.Mark(31, 2); // straddles blocks 0 and 1
    delta.Mark(0x2C00 + 5, 1);
    std::vector<u32> packet;
    delta.Collect(std::span<const u32, NumDwords>{regs.data(), NumDwords}, packet);
    ASSERT_EQ(packet.size(), 3 * 32u + 4u); // two runs: blocks 0..1 and the distant block
    EXPECT_EQ(packet[0], 0u);
    EXPECT_EQ(packet[1], 2u);
    EXPECT_EQ(packet[2 + 2 * 32], 0x2C00u / 32);
    EXPECT_EQ(packet[3 + 2 * 32], 1u);
    packet.clear();
    delta.Collect(std::span<const u32, NumDwords>{regs.data(), NumDwords}, packet);
    EXPECT_TRUE(packet.empty());
}

TEST(RegsDelta, MarkAllSendsEveryBlockAndIgnoresWritesPastTheEnd) {
    std::vector<u32> regs(NumDwords, 3);
    std::vector<u32> copy(NumDwords, 0);
    Delta delta;
    delta.Mark(NumDwords, 4);
    EXPECT_FALSE(delta.Any());
    delta.Mark(NumDwords - 2, 8); // clamped to the last block
    delta.MarkAll();
    std::vector<u32> packet;
    delta.Collect(std::span<const u32, NumDwords>{regs.data(), NumDwords}, packet);
    // Collect emits at most one contiguous run per 64-block bitmap word.
    EXPECT_EQ(packet.size(), NumDwords + 2u * ((Delta::NumBlocks + 63u) / 64u));
    Delta::Apply(packet, std::span<u32, NumDwords>{copy.data(), NumDwords});
    EXPECT_EQ(copy, regs);
}

TEST(DrawPipe, RunsWorkInOrderOnTheRecorderThread) {
    std::thread::id recorder_seen{};
    AmdGpu::DrawPipe pipe{[&] { recorder_seen = std::this_thread::get_id(); }};
    std::vector<int> order;
    std::atomic<bool> off_thread{false};
    for (int i = 0; i < 5000; ++i) {
        pipe.Push([&, i] {
            order.push_back(i);
            if (!pipe.OnRecorderThread()) {
                off_thread = true;
            }
        });
    }
    pipe.Drain();
    ASSERT_EQ(order.size(), 5000u);
    for (int i = 0; i < 5000; ++i) {
        ASSERT_EQ(order[i], i);
    }
    EXPECT_FALSE(off_thread);
    EXPECT_EQ(pipe.RecorderThreadId(), recorder_seen);
    EXPECT_FALSE(pipe.OnRecorderThread());
}

TEST(DrawPipe, DrainWaitsForWorkAlreadyRunning) {
    AmdGpu::DrawPipe pipe{nullptr};
    std::atomic<int> done{0};
    for (int i = 0; i < 8; ++i) {
        pipe.Push([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            ++done;
        });
    }
    pipe.Drain();
    EXPECT_EQ(done.load(), 8);
    // Draining an idle pipe returns at once; a drain on the recorder thread is a no-op.
    pipe.Drain();
    pipe.Push([&] {
        pipe.Drain();
        ++done;
    });
    pipe.Drain();
    EXPECT_EQ(done.load(), 9);
}

TEST(DrawPipe, DrainWaitsForAnIdleHookAlreadyUsingTheCaches) {
    using namespace std::chrono_literals;
    std::binary_semaphore entered{0}, release{0}, drained{0};
    bool armed = false; // only the recorder reads or writes this flag
    AmdGpu::DrawPipe pipe{nullptr, AmdGpu::DrawPipe::DefaultMaxPending, [&] {
        if (std::exchange(armed, false)) { entered.release(); release.acquire(); }
    }};
    pipe.Push([&] { armed = true; });
    entered.acquire();
    EXPECT_FALSE(pipe.QueueIdle());
    std::jthread caller{[&] { pipe.Drain(); drained.release(); }};
    EXPECT_FALSE(drained.try_acquire_for(100ms));
    release.release();
}

TEST(DrawPipe, IdleWorkCompletesAfterReleaseWithoutAnotherPush) {
    using namespace std::chrono_literals;
    bool pending = false; // only accessed on the recorder
    std::binary_semaphore done{0};
    AmdGpu::DrawPipe pipe{nullptr, AmdGpu::DrawPipe::DefaultMaxPending, [&] {
        if (std::exchange(pending, false)) {
            EXPECT_FALSE(pipe.IsExclusive());
            done.release();
        }
    }};
    for (int i = 0; i < 100; ++i) {
        pipe.Push([&] { pending = true; });
        pipe.Drain();
        pipe.ReleaseExclusive();
        ASSERT_TRUE(done.try_acquire_for(2s));
    }
}

TEST(DrawPipe, BoundsTheQueueAndKeepsOrderUnderBackpressure) {
    AmdGpu::DrawPipe pipe{nullptr, 16};
    std::vector<int> order;
    for (int i = 0; i < 1000; ++i) {
        pipe.Push([&, i] {
            if (i % 100 == 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            order.push_back(i);
        });
    }
    pipe.Drain();
    ASSERT_EQ(order.size(), 1000u);
    for (int i = 0; i < 1000; ++i) {
        ASSERT_EQ(order[i], i);
    }
    const auto stats = pipe.TakeStats();
    EXPECT_EQ(stats.pushed, 1000u);
    EXPECT_LE(stats.max_queued, 16u);
}

TEST(DrawPipe, StateWrittenBeforeADrainIsVisibleAfterIt) {
    // The command thread reads results (a GDS value, a fence) only after draining.
    AmdGpu::DrawPipe pipe{nullptr};
    std::mt19937 rng{7};
    u64 value = 0;
    for (int round = 0; round < 2000; ++round) {
        const u64 expected = rng();
        const int jobs = int(rng() % 4);
        for (int j = 0; j < jobs; ++j) {
            pipe.Push([] {});
        }
        pipe.Push([&value, expected] { value = expected; });
        pipe.Drain();
        ASSERT_EQ(value, expected);
    }
}

// PERF-050: urgent work runs between two queued jobs, not behind all of them.
TEST(DrawPipe, UrgentWorkRunsBeforeTheQueuedBacklog) {
    AmdGpu::DrawPipe pipe{nullptr};
    std::atomic<int> ran{0};
    std::atomic<bool> release{false};
    pipe.Push([&] {
        while (!release.load()) {
            std::this_thread::yield();
        }
        ++ran;
    });
    for (int i = 0; i < 200; ++i) {
        pipe.Push([&] {
            const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds{200};
            while (std::chrono::steady_clock::now() < until) {
            }
            ++ran;
        });
    }
    std::atomic<int> ran_before_urgent{-1};
    std::binary_semaphore done{0};
    pipe.PushUrgent([&] {
        ran_before_urgent = ran.load();
        done.release();
    });
    release = true;
    done.acquire();
    EXPECT_LE(ran_before_urgent.load(), 2) << "urgent work waited for the backlog";
    pipe.Drain();
    pipe.ReleaseExclusive();
    EXPECT_EQ(ran.load(), 201);
}

// PERF-050: after a drain the caller owns the caches: urgent work waits for it (or the caller
// runs it), and never runs on the recorder at the same time as the caller's own cache use.
TEST(DrawPipe, UrgentWorkNeverOverlapsTheDrainedCaller) {
    AmdGpu::DrawPipe pipe{nullptr};
    std::atomic<int> users{0};
    std::atomic<bool> overlap{false};
    const auto use_caches = [&] {
        if (users.fetch_add(1) != 0) {
            overlap = true;
        }
        const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds{20};
        while (std::chrono::steady_clock::now() < until) {
        }
        users.fetch_sub(1);
    };
    std::atomic<bool> stop{false};
    std::atomic<int> urgent_done{0};
    std::thread sender{[&] {
        while (!stop.load()) {
            std::binary_semaphore sem{0};
            pipe.PushUrgent([&] {
                use_caches();
                sem.release();
            });
            sem.acquire();
            ++urgent_done;
        }
    }};
    for (int round = 0; round < 400; ++round) {
        for (int i = 0; i < 5; ++i) {
            pipe.Push(use_caches);
        }
        pipe.Drain();
        use_caches(); // the command thread's own cache use after a drain
        pipe.RunUrgentIfExclusive();
        use_caches();
        if (round % 3 == 0) {
            pipe.ReleaseExclusive();
        }
    }
    pipe.ReleaseExclusive();
    stop = true;
    sender.join();
    EXPECT_FALSE(overlap.load());
    EXPECT_GT(urgent_done.load(), 0);
}

// draw_pipe.cpp names its threads, places them on performance cores, and reports its stage
// barriers (DIAG-069) and recorder core placement (PERF-088) through the logger every few
// seconds; none of it is what these tests check.
std::array<Common::Log::Level, Common::Log::NUM_LOG_CLASSES> Common::Log::g_class_levels{};

void Common::Log::VLog(Class, Level, const char*, int, const char*, fmt::string_view,
                       fmt::format_args) {}

namespace Common {
void SetCurrentThreadName(const char*) {}
void PreferPerformanceCores() {}
void ClaimRendererCore(RendererCore) {}
void UpdateCoreOwner(u32, bool) {}
int CurrentCoreIsFast() {
    return -1; // not known, as on a CPU without performance and efficiency cores
}
} // namespace Common

// The buffer stage is on by default with the direct renderer (buffer_cache/direct_memory.cpp).
bool VideoCore::DirectMemory::Enabled() {
    return true;
}
