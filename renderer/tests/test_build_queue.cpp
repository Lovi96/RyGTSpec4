// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <future>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "video_core/renderer_vulkan/build_queue.h"
#include "video_core/renderer_vulkan/compile_play_policy.h"

using Vulkan::BuildQueue;
using namespace std::chrono_literals;

namespace {
struct Popped {
    bool success{};
    bool background{};
    bool heavy{};
    bool read_ahead{};
    BuildQueue::Job job;
};

Popped Pop(BuildQueue& queue, std::stop_token stop = {}) {
    Popped result;
    result.success = queue.Pop(result.job, result.background, stop, &result.heavy, &result.read_ahead);
    return result;
}

void Finish(BuildQueue& queue, const Popped& result) {
    if (result.background) {
        queue.FinishedBackground(result.heavy);
    } else {
        queue.FinishedForeground(result.heavy, result.read_ahead);
    }
}

// Always stop and join the worker, including when an expectation fails.
class WaitingPop {
public:
    explicit WaitingPop(BuildQueue& queue_) : queue{queue_}, future{promise.get_future()},
        worker{[this](std::stop_token stop) { promise.set_value(Pop(queue, stop)); }} {}
    ~WaitingPop() {
        worker.request_stop();
        queue.NotifyAll();
    }
    bool Ready(std::chrono::milliseconds timeout = 2s) {
        return future.wait_for(timeout) == std::future_status::ready;
    }
    Popped Get() { return future.get(); }
    void Stop() { worker.request_stop(); queue.NotifyAll(); }
private:
    BuildQueue& queue;
    std::promise<Popped> promise;
    std::future<Popped> future;
    std::jthread worker;
};

struct HeavySlots { // FIX-SGT-478
    BuildQueue& queue;
    std::vector<Popped> jobs;

    void Fill(BuildQueue::Kind last_kind) {
        const unsigned limit = Vulkan::CompilerWorkerBudget::HeavyQueueLimit();
        jobs.reserve(limit);
        std::promise<void> done;
        auto ready = done.get_future();
        std::jthread worker{[&](std::stop_token stop) {
            for (unsigned i = 0; i < limit; ++i) {
                queue.Push([] {}, i + 1 == limit ? last_kind : BuildQueue::Kind::Urgent, true);
                auto job = Pop(queue, stop);
                if (!job.success) break;
                jobs.push_back(std::move(job));
            }
            done.set_value();
        }};
        ASSERT_EQ(ready.wait_for(2s), std::future_status::ready);
        ASSERT_EQ(jobs.size(), limit);
        for (const auto& job : jobs) ASSERT_TRUE(job.heavy);
        ASSERT_EQ(jobs.back().background, last_kind == BuildQueue::Kind::Background);
    }

    void ReleaseOne() {
        Finish(queue, jobs.back());
        jobs.pop_back();
    }

    ~HeavySlots() {
        while (!jobs.empty()) ReleaseOne();
    }
};
} // namespace

TEST(BuildQueue, PriorityAndOrdering) {
    BuildQueue queue{4, 2};
    std::vector<std::string> order;
    const auto push = [&](const char* name, BuildQueue::Kind kind) {
        queue.Push([&, name] { order.emplace_back(name); }, kind);
    };
    push("background", BuildQueue::Kind::Background);
    push("normal1", BuildQueue::Kind::Normal);
    push("soon1", BuildQueue::Kind::Soon);
    push("urgent1", BuildQueue::Kind::Urgent);
    push("normal2", BuildQueue::Kind::Normal);
    push("soon2", BuildQueue::Kind::Soon);
    push("urgent2", BuildQueue::Kind::Urgent);
    for (int i = 0; i < 7; ++i) {
        auto result = Pop(queue);
        ASSERT_TRUE(result.success);
        result.job();
        Finish(queue, result);
    }
    EXPECT_EQ(order, (std::vector<std::string>{"urgent2", "urgent1", "soon1", "soon2",
                                               "normal1", "normal2", "background"}));
}

TEST(BuildQueue, SoonCountsAsPendingAndForegroundUntilFinished) {
    BuildQueue queue{2, 1};
    EXPECT_TRUE(queue.ForegroundIdle());
    queue.Push([] {}, BuildQueue::Kind::Soon);
    EXPECT_EQ(queue.Pending(), 1u);
    EXPECT_FALSE(queue.ForegroundIdle());
    auto result = Pop(queue);
    ASSERT_TRUE(result.success);
    EXPECT_FALSE(result.background);
    EXPECT_EQ(queue.Pending(), 0u);
    EXPECT_FALSE(queue.ForegroundIdle());
    Finish(queue, result);
    EXPECT_TRUE(queue.ForegroundIdle());
}

TEST(BuildQueue, SoonWakesWorkerWhileBackgroundPaused) {
    BuildQueue queue{2, 1};
    queue.PauseBackground(BuildQueue::Clock::now() + 1h);
    queue.Push([] {}, BuildQueue::Kind::Background);
    WaitingPop waiting{queue};
    EXPECT_FALSE(waiting.Ready(50ms));
    queue.Push([] {}, BuildQueue::Kind::Soon);
    const bool ready = waiting.Ready();
    EXPECT_TRUE(ready);
    if (ready) {
        auto result = waiting.Get();
        EXPECT_TRUE(result.success);
        EXPECT_FALSE(result.background);
        if (result.success) Finish(queue, result);
    }
    EXPECT_EQ(queue.BackgroundQueued(), 1u);
}

// FEAT-SGT-403: boosted, foreground jobs (the preparation tour's builds) run on every boost
// worker, not only the play's foreground limit; unboosted, the limit holds again.
TEST(BuildQueue, BoostRaisesForegroundLimit) {
    BuildQueue queue{2, 1, 4};
    for (int i = 0; i < 5; ++i) queue.Push([] {}, BuildQueue::Kind::Normal);
    queue.SetBoost(true);
    std::vector<Popped> running;
    for (int i = 0; i < 4; ++i) {
        running.push_back(Pop(queue));
        ASSERT_TRUE(running.back().success);
        ASSERT_FALSE(running.back().background);
    }
    {
        WaitingPop waiting{queue};
        EXPECT_FALSE(waiting.Ready(50ms)); // 4 of 4 boost workers busy
        waiting.Stop();
    }
    queue.SetBoost(false);
    Finish(queue, running.back());
    running.pop_back();
    {
        WaitingPop waiting{queue};
        EXPECT_FALSE(waiting.Ready(50ms)); // 3 running, the play's limit is 2
        waiting.Stop();
    }
    for (auto& result : running) Finish(queue, result);
    auto last = Pop(queue);
    ASSERT_TRUE(last.success);
    Finish(queue, last);
}

TEST(BuildQueue, SoonWaitsForSharedTotalCapacity) {
    BuildQueue queue{1, 1};
    queue.Push([] {}, BuildQueue::Kind::Background);
    auto first = Pop(queue);
    ASSERT_TRUE(first.success);
    ASSERT_TRUE(first.background);
    queue.Push([] {}, BuildQueue::Kind::Soon);
    WaitingPop waiting{queue};
    EXPECT_FALSE(waiting.Ready(50ms));
    Finish(queue, first);
    const bool ready = waiting.Ready();
    EXPECT_TRUE(ready);
    if (ready) {
        auto result = waiting.Get();
        EXPECT_TRUE(result.success);
        EXPECT_FALSE(result.background);
        if (result.success) Finish(queue, result);
    }
}

TEST(BuildQueue, HeavyCapacityIsSharedAndReleasedAcrossKinds) {
    for (auto kind : {BuildQueue::Kind::Urgent, BuildQueue::Kind::Soon,
                      BuildQueue::Kind::Normal, BuildQueue::Kind::Background}) {
        BuildQueue queue{Vulkan::CompilerWorkerBudget::HeavyQueueLimit() + 2, 2};
        HeavySlots slots{queue, {}};
        ASSERT_NO_FATAL_FAILURE(slots.Fill(kind));
        queue.Push([] {}, BuildQueue::Kind::Soon, true);
        WaitingPop waiting{queue};
        EXPECT_FALSE(waiting.Ready(50ms));
        slots.ReleaseOne();
        const bool ready = waiting.Ready();
        EXPECT_TRUE(ready);
        if (ready) {
            auto result = waiting.Get();
            EXPECT_TRUE(result.success);
            EXPECT_TRUE(result.heavy);
            EXPECT_FALSE(result.background);
            if (result.success) Finish(queue, result);
        }
    }
}

TEST(BuildQueue, BlockedHeavySoonAllowsLighterWorkToRun) {
    BuildQueue queue{Vulkan::CompilerWorkerBudget::HeavyQueueLimit() + 2, 2};
    HeavySlots slots{queue, {}};
    ASSERT_NO_FATAL_FAILURE(slots.Fill(BuildQueue::Kind::Urgent));
    queue.Push([] {}, BuildQueue::Kind::Soon, true);
    queue.Push([] {}, BuildQueue::Kind::Normal);
    queue.Push([] {}, BuildQueue::Kind::Background);

    WaitingPop normal_wait{queue};
    const bool normal_ready = normal_wait.Ready();
    EXPECT_TRUE(normal_ready);
    if (!normal_ready) {
        return;
    }
    auto normal = normal_wait.Get();
    ASSERT_TRUE(normal.success);
    EXPECT_FALSE(normal.background);
    EXPECT_FALSE(normal.heavy);
    WaitingPop background_wait{queue};
    const bool background_ready = background_wait.Ready();
    EXPECT_TRUE(background_ready);
    if (!background_ready) {
        Finish(queue, normal);
        return;
    }
    auto background = background_wait.Get();
    ASSERT_TRUE(background.success);
    EXPECT_TRUE(background.background);
    EXPECT_FALSE(background.heavy);
    Finish(queue, normal);
    Finish(queue, background);

    WaitingPop waiting{queue};
    EXPECT_FALSE(waiting.Ready(50ms));
    slots.ReleaseOne();
    const bool ready = waiting.Ready();
    EXPECT_TRUE(ready);
    if (ready) {
        auto result = waiting.Get();
        EXPECT_TRUE(result.success);
        EXPECT_TRUE(result.heavy);
        EXPECT_FALSE(result.background);
        if (result.success) Finish(queue, result);
    }
}
TEST(BuildQueue, BoostUsesSharedCapacityForForegroundAndBackground) {
    BuildQueue queue{1, 1, 2};
    queue.SetBoost(true);
    queue.Push([] {}, BuildQueue::Kind::Background);
    queue.Push([] {}, BuildQueue::Kind::Background);
    auto first = Pop(queue);
    auto second = Pop(queue);
    ASSERT_TRUE(first.success && second.success);
    EXPECT_TRUE(first.background && second.background);
    queue.Push([] {}, BuildQueue::Kind::Soon);
    WaitingPop waiting{queue};
    EXPECT_FALSE(waiting.Ready(50ms));
    Finish(queue, first);
    const bool ready = waiting.Ready();
    EXPECT_TRUE(ready);
    if (ready) {
        auto result = waiting.Get();
        EXPECT_TRUE(result.success);
        EXPECT_FALSE(result.background);
        if (result.success) Finish(queue, result);
    }
    Finish(queue, second);
}

TEST(BuildQueue, StopAndNotifyWakeWaitingWorker) {
    BuildQueue queue{2, 1};
    WaitingPop waiting{queue};
    EXPECT_FALSE(waiting.Ready(50ms));
    waiting.Stop();
    const bool ready = waiting.Ready();
    EXPECT_TRUE(ready);
    if (ready) EXPECT_FALSE(waiting.Get().success);
}

TEST(BuildQueue, ReadAheadPacingLeavesScreenAndSoonRunnable) {
    BuildQueue queue{4, 2};
    queue.SetReadAheadLimit(1);
    queue.Push([] {}, BuildQueue::Kind::Normal);
    auto first = Pop(queue);
    ASSERT_TRUE(first.success);
    ASSERT_TRUE(first.read_ahead);
    queue.Push([] {}, BuildQueue::Kind::Normal);
    WaitingPop waiter(queue);
    EXPECT_FALSE(waiter.Ready(30ms));
    queue.Push([] {}, BuildQueue::Kind::Screen);
    ASSERT_TRUE(waiter.Ready());
    auto screen = waiter.Get();
    EXPECT_FALSE(screen.read_ahead);
    Finish(queue, screen);
    WaitingPop next(queue);
    EXPECT_FALSE(next.Ready(30ms));
    queue.SetReadAheadLimit(2);
    ASSERT_TRUE(next.Ready());
    auto second = next.Get();
    EXPECT_TRUE(second.read_ahead);
    Finish(queue, second);
    Finish(queue, first);
}

TEST(BuildQueue, ScreenFollowsUrgentAndPrecedesSoon) {
    BuildQueue queue{4, 2};
    std::vector<int> order;
    queue.Push([&] { order.push_back(2); }, BuildQueue::Kind::Soon);
    queue.Push([&] { order.push_back(1); }, BuildQueue::Kind::Screen);
    queue.Push([&] { order.push_back(0); }, BuildQueue::Kind::Urgent);
    for (int i = 0; i != 3; ++i) {
        auto next = Pop(queue);
        ASSERT_TRUE(next.success);
        next.job();
        Finish(queue, next);
    }
    EXPECT_EQ(order, (std::vector<int>{0, 1, 2}));
}

TEST(BuildQueue, CatchUpExpandsAndShrinksAdmissionWithoutInterruptingJobs) {
    BuildQueue queue{1, 1, 4};
    queue.Push([] {}, BuildQueue::Kind::Soon);
    auto first = Pop(queue);
    ASSERT_TRUE(first.success);
    queue.Push([] {}, BuildQueue::Kind::Soon);
    WaitingPop waiter(queue);
    EXPECT_FALSE(waiter.Ready(30ms));
    queue.SetForegroundLimit(2);
    ASSERT_TRUE(waiter.Ready());
    auto second = waiter.Get();
    queue.SetForegroundLimit(1);
    queue.Push([] {}, BuildQueue::Kind::Soon);
    WaitingPop third(queue);
    EXPECT_FALSE(third.Ready(30ms));
    Finish(queue, first);
    EXPECT_FALSE(third.Ready(30ms));
    Finish(queue, second);
    ASSERT_TRUE(third.Ready());
    auto last = third.Get();
    Finish(queue, last);
}

TEST(BuildQueue, PartialOptionalWorkerGrowthKeepsExistingWorkers) {
    std::vector<int> workers{1, 2};
    unsigned calls = 0;
    EXPECT_FALSE(Vulkan::TryGrowCompileWorkers(workers, 5, [&] {
        if (++calls == 2) throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again));
        workers.push_back(3);
    }));
    EXPECT_EQ(workers, (std::vector<int>{1, 2, 3}));
    EXPECT_TRUE(Vulkan::TryGrowCompileWorkers(workers, 5, [&] { workers.push_back(4); }));
    EXPECT_EQ(workers.size(), 5u);
}

TEST(BuildQueue, StartupBoostIgnoresGameplayReadAheadPacing) {
    BuildQueue queue{2, 2, 2};
    queue.SetReadAheadLimit(1);
    queue.Push([] {}, BuildQueue::Kind::Normal);
    auto first = Pop(queue);
    queue.Push([] {}, BuildQueue::Kind::Normal);
    WaitingPop waiter(queue);
    EXPECT_FALSE(waiter.Ready(30ms));
    queue.SetBoost(true);
    ASSERT_TRUE(waiter.Ready());
    auto second = waiter.Get();
    Finish(queue, second);
    Finish(queue, first);
}

// shadgt7's queue tests, on shadGT's queue (no background workers).
TEST(BuildQueue, MergedOrderWithTessellatedReadAhead) {
    // Urgent (last first), then FIX-GT7-009's screen jobs, PERF-GT7-025's soon ones, PERF-171's
    // tessellated read-ahead ones and the normal ones, each in order.
    BuildQueue queue{4, 0};
    std::vector<std::string> order;
    queue.Push([&] { order.push_back("normal"); }, BuildQueue::Kind::Normal);
    queue.Push([&] { order.push_back("tess1"); }, BuildQueue::Kind::Tessellated);
    queue.Push([&] { order.push_back("soon1"); }, BuildQueue::Kind::Soon);
    queue.Push([&] { order.push_back("screen1"); }, BuildQueue::Kind::Screen);
    queue.Push([&] { order.push_back("urgent1"); }, BuildQueue::Kind::Urgent);
    queue.Push([&] { order.push_back("tess2"); }, BuildQueue::Kind::Tessellated);
    queue.Push([&] { order.push_back("soon2"); }, BuildQueue::Kind::Soon);
    queue.Push([&] { order.push_back("screen2"); }, BuildQueue::Kind::Screen);
    queue.Push([&] { order.push_back("urgent2"); }, BuildQueue::Kind::Urgent);
    EXPECT_EQ(queue.Pending(), 9u);
    for (int i = 0; i < 9; ++i) {
        auto popped = Pop(queue);
        ASSERT_TRUE(popped.success);
        EXPECT_EQ(popped.read_ahead, i >= 6);
        popped.job();
        Finish(queue, popped);
    }
    EXPECT_EQ(order, (std::vector<std::string>{"urgent2", "urgent1", "screen1", "screen2",
                                               "soon1", "soon2", "tess1", "tess2", "normal"}));
    EXPECT_TRUE(queue.ForegroundIdle());
}

TEST(BuildQueue, ExtraRunningWidens) {
    // PERF-GT7-021.
    BuildQueue queue{1, 0};
    queue.Push([] {}, BuildQueue::Kind::Tessellated);
    queue.Push([] {}, BuildQueue::Kind::Normal);
    queue.SetExtraRunning(1);
    auto first = Pop(queue);
    ASSERT_TRUE(first.success);
    WaitingPop second(queue);
    ASSERT_TRUE(second.Ready()) << "two may run with one extra";
    auto popped = second.Get();
    ASSERT_TRUE(popped.success);
    Finish(queue, first);
    Finish(queue, popped);
    EXPECT_TRUE(queue.ForegroundIdle());
}

TEST(BuildQueue, BackgroundLimitHoldsReadAheadOnly) {
    // FIX-GT7-022: read-ahead jobs (tessellated, normal) start only under the background limit;
    // the jobs of draws (urgent, screen, soon) up to the full limit.
    BuildQueue queue{4, 0};
    queue.SetBackgroundLimit(1);
    std::vector<std::string> order;
    queue.Push([&] { order.push_back("normal"); }, BuildQueue::Kind::Normal);
    queue.Push([&] { order.push_back("tess"); }, BuildQueue::Kind::Tessellated);
    queue.Push([&] { order.push_back("screen"); }, BuildQueue::Kind::Screen);
    queue.Push([&] { order.push_back("soon"); }, BuildQueue::Kind::Soon);
    queue.Push([&] { order.push_back("urgent"); }, BuildQueue::Kind::Urgent);
    std::vector<Popped> running;
    for (int i = 0; i < 3; ++i) {
        running.push_back(Pop(queue));
        ASSERT_TRUE(running.back().success);
        running.back().job();
    }
    EXPECT_EQ(order, (std::vector<std::string>{"urgent", "screen", "soon"}));
    WaitingPop waiter(queue);
    EXPECT_FALSE(waiter.Ready(50ms)) << "no read-ahead job starts while three draw jobs run";
    for (const auto& popped : running) {
        Finish(queue, popped);
    }
    ASSERT_TRUE(waiter.Ready());
    auto next = waiter.Get();
    ASSERT_TRUE(next.success);
    next.job();
    EXPECT_EQ(order.back(), "tess");
    Finish(queue, next);
    EXPECT_EQ(queue.Pending(), 1u);
}

TEST(BuildQueue, DrawJobTakesTheFreeWorker) {
    // FIX-GT7-022: with read-ahead jobs held at the background limit, a draw's job queued later
    // starts at once on a free worker.
    BuildQueue queue{2, 0};
    queue.SetBackgroundLimit(1);
    queue.Push([] {}, BuildQueue::Kind::Normal);
    queue.Push([] {}, BuildQueue::Kind::Normal);
    auto first = Pop(queue);
    ASSERT_TRUE(first.success);
    bool drawn = false;
    WaitingPop waiter(queue);
    EXPECT_FALSE(waiter.Ready(50ms)) << "the second read-ahead job waits";
    queue.Push([&] { drawn = true; }, BuildQueue::Kind::Soon);
    ASSERT_TRUE(waiter.Ready());
    auto next = waiter.Get();
    ASSERT_TRUE(next.success);
    next.job();
    EXPECT_TRUE(drawn) << "the draw's job took the free worker";
    Finish(queue, first);
    Finish(queue, next);
    EXPECT_EQ(queue.Pending(), 1u);
}

TEST(BuildQueue, MaxRunningNarrows) {
    // PERF-GT7-034.
    BuildQueue queue{2, 0};
    queue.SetMaxRunning(1);
    queue.Push([] {}, BuildQueue::Kind::Normal);
    queue.Push([] {}, BuildQueue::Kind::Normal);
    auto first = Pop(queue);
    ASSERT_TRUE(first.success);
    WaitingPop second(queue);
    EXPECT_FALSE(second.Ready(50ms)) << "one job at a time after SetMaxRunning(1)";
    Finish(queue, first);
    ASSERT_TRUE(second.Ready());
    auto next = second.Get();
    ASSERT_TRUE(next.success);
    Finish(queue, next);
}

TEST(BuildQueue, BuildJobsCountQueuedAndRunning) {
    // FIX-GT7-100: the compile notice's count.
    BuildQueue queue{2, 1};
    const u32 before = Vulkan::g_build_jobs.load();
    queue.Push([] {}, BuildQueue::Kind::Soon);
    queue.Push([] {}, BuildQueue::Kind::Background);
    EXPECT_EQ(Vulkan::g_build_jobs.load(), before + 2);
    auto soon = Pop(queue);
    auto background = Pop(queue);
    ASSERT_TRUE(soon.success && background.success);
    EXPECT_TRUE(background.background);
    EXPECT_EQ(Vulkan::g_build_jobs.load(), before + 2);
    Finish(queue, soon);
    Finish(queue, background);
    EXPECT_EQ(Vulkan::g_build_jobs.load(), before);
}

// PERF-GT7-806: a stored pipeline's load doesn't wait behind a race's two builds of new ones, and
// no more than the stored limit run at once.
TEST(BuildQueue, StoredJobsHaveWorkersOfTheirOwn) {
    BuildQueue queue{6, 1};
    queue.SetForegroundLimit(1);
    queue.SetStoredLimit(2);
    const auto take = [&](bool& stored) {
        BuildQueue::Job job;
        bool background{}, heavy{}, read_ahead{};
        EXPECT_TRUE(queue.Pop(job, background, {}, &heavy, &read_ahead, &stored));
        EXPECT_FALSE(background);
        job();
    };
    std::string order;
    queue.Push([&] { order += 'n'; }, BuildQueue::Kind::Soon);
    bool stored = true;
    take(stored);
    EXPECT_FALSE(stored);
    queue.Push([&] { order += 'm'; }, BuildQueue::Kind::Urgent);
    for (int i = 0; i < 3; ++i) queue.Push([&] { order += 's'; }, BuildQueue::Kind::Stored);
    take(stored);
    EXPECT_TRUE(stored);
    take(stored);
    EXPECT_TRUE(stored);
    EXPECT_EQ(queue.Pending(), 2u); // the third stored one and the new one wait
    queue.FinishedStored();
    take(stored);
    EXPECT_TRUE(stored);
    queue.FinishedForeground();
    take(stored);
    EXPECT_FALSE(stored);
    EXPECT_EQ(order, "nsssm");
    queue.FinishedStored();
    queue.FinishedStored();
    EXPECT_FALSE(queue.ForegroundIdle());
    queue.FinishedForeground();
    EXPECT_TRUE(queue.ForegroundIdle());
}

// PERF-SGT-505: slow frames out of a race don't hold the builds back where the race is known.
TEST(CompilePlayPolicy, OnlyARaceNarrowsWhereItIsKnown) {
    using Vulkan::CompilePlay::NarrowsBuilds;
    // A cold start's slow opening and menus: "in play" by frame time, no race session.
    EXPECT_FALSE(NarrowsBuilds(true, false, true, true));
    // A race that runs.
    EXPECT_TRUE(NarrowsBuilds(true, true, true, true));
    // A race's loading and pre-race screen, a pause.
    EXPECT_FALSE(NarrowsBuilds(false, true, true, true));
    // Without the race signal the frame-time measure is all there is.
    EXPECT_TRUE(NarrowsBuilds(true, false, false, true));
    EXPECT_FALSE(NarrowsBuilds(false, false, false, true));
}

TEST(CompilePlayPolicy, SwitchedOffPlayNarrowsAsBefore) {
    using Vulkan::CompilePlay::NarrowsBuilds;
    for (const bool session : {false, true}) {
        for (const bool known : {false, true}) {
            EXPECT_TRUE(NarrowsBuilds(true, session, known, false));
            EXPECT_FALSE(NarrowsBuilds(false, session, known, false));
        }
    }
}
