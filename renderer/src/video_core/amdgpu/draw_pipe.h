// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <vector>
#include <condition_variable>
#include <chrono>
#include <deque>
#include <unordered_map>
#include <functional>
#include <mutex>
#include <thread>

#include "common/diagnostics.h"
#include "common/lean_mutex.h"
#include "common/types.h"
#include "common/unique_function.h"

namespace AmdGpu {

/// FEAT-SGT-094: the jobs this thread has taken up as a recorder (0: it is none). A draw knows by it
/// that nothing ran between it and the draw before.
inline thread_local u64 t_recorder_jobs = 0;

/// DIAG-GT7-005 (SHADGT_NATIVE_AB=1 or SHADGT_DIAG_RECORDER_PARTS=1): the recorder thread's time
/// while it runs jobs, by part. Each part counts its own time only (a draw inside a draw job is
/// the draw's); the time waiting for jobs is not counted.
#ifdef RYGT_VR_DEV
/// DIAG-GT7-402: what the recorder's present job is: 1 a draw, 2 a repeated one, 3 a dispatch; and the picture's size.
inline u32 g_job_kind = 0, g_job_width = 0, g_job_height = 0; // the recorder's thread only
/// DIAG-GT7-878 (RYGT_TEST_ANEW=1): the job's draw is one the repeat test never sees.
struct AnewDraw {
    u32 what = 0; ///< 0 none; kind (1 geometry shader, 2 tessellated, 3 quad list, 4 other) | AsBefore | OtherPiece
    bool indexed = false, lds = false;
    std::array<u64, 5> programs{}; ///< by SwStage
    static constexpr u32 AsBefore = 8;    ///< state and mesh are the draw before's, only user data may differ
    static constexpr u32 OtherPiece = 16; ///< state only: other indices
};
inline AnewDraw g_anew{}; // the recorder's thread only
#endif
namespace RecorderParts {
enum class Part : u32 {
    Jobs,       ///< jobs outside the parts below (copies, waits, events...)
    DrawJobs,   ///< a draw or dispatch job around the renderer's draw: registers, selection
    Draws,      ///< the native renderer's draws
    Dispatches, ///< and dispatches
    Labels,     ///< label and fence writes
    Dmas,       ///< DMA copies
    Splices,    ///< native lists run in the scheduler's command buffer
    Submits,    ///< scheduler flushes and submits (around the splices)
    Uploads,    ///< image uploads and inits before the work (PrepareImages)
    WriteBacks, ///< pictures written back to guest memory (NAT-112)
    GpuWaits,   ///< waits for the GPU (scheduler Wait)
    Ahead,      ///< PERF-GT7-008: lists begun while the recorder waits for jobs
    Count,
};
inline constexpr u32 PartCount = static_cast<u32>(Part::Count);
#ifdef SHADGT_DIAGNOSTICS
// PERF-SGT-367: checked by every scope and job (Common::DiagSwitch).
inline constinit Common::DiagSwitch g_on{[] {
    const char* ab = Common::DiagEnv("SHADGT_NATIVE_AB");
    const char* parts = Common::DiagEnv("SHADGT_DIAG_RECORDER_PARTS");
    return (ab && ab[0] == '1') || (parts && parts[0] == '1');
}};
inline bool On() {
    return g_on.On();
}
/// The recorder runs jobs from here to the end of the scope (Jobs until a part starts).
class Running {
public:
    Running() noexcept;
    ~Running();
    Running(const Running&) = delete;
    Running& operator=(const Running&) = delete;

private:
    bool active;
};
/// A part, from here to the end of the scope (nothing outside Running, or on other threads).
class Scope {
public:
    // PERF-SGT-367: while the parts are off, a scope is a load and a branch where it is made,
    // not two calls (0.4 % of the recorder thread in a GT7 replay). Only Running sets t_running,
    // and only while On(): Enter finds out whether a Running encloses this scope.
    explicit Scope(Part part) noexcept {
        if (On()) [[unlikely]] {
            Enter(part);
        }
    }
    ~Scope() {
        if (active) [[unlikely]] {
            Leave();
        }
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    void Enter(Part part) noexcept;
    void Leave() noexcept;

    Part previous{};
    bool active = false;
};
/// This thread's nanoseconds by part since the last call.
std::array<u64, PartCount> Take();
#else
// Without diagnostics the parts are never timed (several scopes a draw, each a call).
constexpr bool On() {
    return false;
}
class Running {
public:
    Running() noexcept = default;
    Running(const Running&) = delete;
    Running& operator=(const Running&) = delete;
};
class Scope {
public:
    explicit constexpr Scope(Part) noexcept {}
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
};
inline std::array<u64, PartCount> Take() {
    return {};
}
#endif
} // namespace RecorderParts

/// PERF-031: the second stage of the GPU command processor. The command thread (stage A) keeps
/// decoding PM4 and the register file; the work that records Vulkan commands and touches the
/// buffer and texture caches (draws, dispatches, copies, fences) runs here, in submission
/// order, on the recorder thread (stage B). Anything else that needs the rasterizer drains the
/// pipe first, so the caches only ever have one user.
///
/// Design after the two-stage pipeline of the Bloodborne PC port (bbport, GPL-2.0-or-later,
/// https://github.com/deadinside28/bloodborne_pc, docs/parallel_gpu.md); written for shadGT.
class DrawPipe {
public:
    using Work = Common::UniqueFunction<void>;
    /// PERF-067: work done for a job on the buffer stage thread before the recorder runs it;
    /// false when the recorder must have run the job before the stage goes on.
    using Prepare = Common::UniqueFunction<bool>;

    /// PERF-067: how a job orders against the buffer stage running ahead of the recorder.
    enum class JobKind : u8 {
        Barrier, ///< Changes what later jobs read (memory, caches): the stage waits for it.
        Neutral, ///< Reads and writes nothing later jobs' buffer work depends on.
    };

    /// `thread_init` runs first on the recorder thread (thread name, thread-local state).
    static constexpr size_t DefaultMaxPending = 4096;
    /// The idle hook is installed before starting the recorder, avoiding a
    /// setter race. It runs before sleeping and excludes a concurrent Drain.
    explicit DrawPipe(std::function<void()> thread_init,
                      size_t max_pending = DefaultMaxPending,
                      std::function<void()> idle_hook = {});
    ~DrawPipe();

    DrawPipe(const DrawPipe&) = delete;
    DrawPipe& operator=(const DrawPipe&) = delete;

    /// Queues work behind everything pushed before it. Waits while `max_pending` jobs are queued.
    void Push(Work&& work);
    /// PERF-067: the same, with the job's kind and the work the buffer stage does for it first
    /// (only with the stage on; otherwise `prepare` is dropped and the recorder does it all).
    void Push(Work&& work, JobKind kind, Prepare&& prepare = {}, Work&& order = {});

    /// DIAG-114: the recorder's recent waits for work (longer than 50 us).
    struct Idle {
        std::chrono::steady_clock::time_point from;
        std::chrono::steady_clock::time_point to;
    };
    std::vector<Idle> RecentIdle();

    /// R5: runs first on each stage worker thread, with the worker's index.
    static inline void (*worker_init)(u32 index) = nullptr;

    /// PERF-067: whether the buffer stage thread runs (SHADGT_BUFFER_STAGE=1).
    bool HasStage() const noexcept {
        return stage_enabled;
    }

    /// DIAG-069: what the next barrier job pushed from this thread is (a static string).
    static void SetPushTag(const char* tag) noexcept {
        push_tag = tag;
    }

    /// PERF-GT7-046: whether every job pushed so far has finished.
    bool QueueIdle();
    /// Returns once every job pushed so far has finished. A no-op on the recorder thread.
    /// PERF-050: the caller (the command thread) then owns the caches until its next Push or
    /// ReleaseExclusive; urgent work waits for it or is run by it (RunUrgentIfExclusive).
    void Drain();

    /// PERF-050: runs `work` as soon as the caches are free: on the recorder between two jobs
    /// (not behind the queued ones), or on the command thread while it owns them after a drain.
    /// Any thread; does not wait.
    void PushUrgent(Work&& work);

    /// PERF-GT7-398: work that need not stand behind the graphics jobs pushed before it: the recorder runs it
    /// between two jobs, in the order of its own kind, once `after` jobs have finished. Whatever is pushed
    /// later runs after it, as ever.
    void PushFast(Work&& work, u64 after);
    u64 FastRan() const noexcept { ///< recorder thread
        return fast_ran;
    }
    /// Recorder thread, at a point where no job is half done: runs the queued urgent work.
    void RunUrgent();

    /// Command thread: runs the queued urgent work if it owns the caches after a drain.
    void RunUrgentIfExclusive();

    /// Command thread: gives up ownership of the caches taken by Drain (before it goes idle).
    void ReleaseExclusive();

    /// Command thread: whether it owns the caches after a drain.
    bool IsExclusive() {
        std::scoped_lock lk{mutex};
        return exclusive;
    }

    /// PERF-063: jobs pushed so far (command thread) and jobs finished (any thread).
    u64 PushedJobs() const noexcept {
        return pushed_jobs.load(std::memory_order_acquire);
    }
    u64 FinishedJobs() const noexcept {
        return finished_jobs.load(std::memory_order_acquire);
    }

    /// PERF-SGT-488: how many jobs the recorder still has to do (for the thread that queues them).
    u64 JobsLeft() const noexcept {
        const u64 queued = PushedJobs(), done = FinishedJobs();
        return done < queued ? queued - done : 0;
    }

    bool OnRecorderThread() const {
        return std::this_thread::get_id() == recorder_id.load(std::memory_order_acquire);
    }

    std::thread::id RecorderThreadId() const {
        return recorder_id.load(std::memory_order_acquire);
    }

    struct Stats {
        u64 pushed;
        u64 drains;
        u64 drains_that_waited;
        u64 drain_wait_us;
        u64 push_waits;
        u64 recorder_busy_us;
        size_t max_queued;
        u64 stage_prepared; // PERF-067
        u64 stage_syncs;
        u64 stage_barriers;
        // DIAG-084: where the stage's time went (us).
        u64 stage_idle_us;     // waiting for jobs from the command thread
        u64 stage_prepare_us;  // preparing buffers
        u64 stage_lead_us;     // waiting because it was MaxLead jobs ahead
        u64 stage_sync_us;     // waiting for the recorder after a barrier or refused plan
    };
    /// The counters since the previous call (resets them).
    Stats TakeStats();

private:
    void Run(std::stop_token stop);
    // PERF-GT7-722: finished jobs that run again on the thread that pushes, 16 at a time.
    static constexpr size_t ReturnedTogether = 16;
    static constexpr size_t MaxReturned = 4096; ///< with nobody pushing the rest runs again on the recorder
    static constexpr size_t ReturnedAPush = 4;  ///< more than come back, few enough not to hold up a push
    void HandBack(std::vector<Work>& done);
    void RunReturned();
    // PERF-067
    void Forward(Work&& work);
    void RunStage(std::stop_token stop);
    void WaitFinished(u64 jobs);
    struct StageJob {
        Work run;
        Prepare prepare;
        JobKind kind;
        Work order; // R5: run by the dispatcher in job order before `prepare`
    };
    // R5: SHADGT_STAGE_WORKERS > 1: the stage thread dispatches jobs to worker threads that
    // prepare them in parallel, and forwards them to the recorder in order.
    struct InFlight {
        StageJob job;
        std::atomic<bool> done{};
        bool ok{true};
    };
    void RunDispatcher(std::stop_token stop);
    void RunWorker(std::stop_token stop, u32 index);
    void ForwardReady();
    void RedoWindow();
    u32 worker_count{1};
    std::deque<std::unique_ptr<InFlight>> window; // dispatcher only
    std::mutex work_mutex;
    std::condition_variable_any work_items_cv;
    std::deque<InFlight*> work_items;
    std::vector<std::jthread> workers;
    bool stage_enabled{};
    std::mutex stage_mutex;
    std::condition_variable_any stage_cv;
    std::deque<StageJob> stage_queue;
    u64 forwarded{}; // stage thread only
    std::atomic<u64> stage_syncs{};
    std::atomic<u64> stage_prepared{};
    std::atomic<u64> stage_barriers{};
    std::atomic<u64> stage_idle_us{};
    std::atomic<u64> stage_prepare_us{};
    std::atomic<u64> stage_lead_us{};
    std::atomic<u64> stage_sync_us{};
    static inline thread_local const char* push_tag = nullptr; // DIAG-069
    std::unordered_map<const char*, u64> barrier_tags;         // under stage_mutex
    std::chrono::steady_clock::time_point barrier_tags_since{};
    std::mutex stage_wait_mutex;
    std::condition_variable stage_wait_cv;
    std::atomic<u64> stage_wait_target{};
    std::jthread stage;

    std::mutex mutex;
    std::condition_variable_any work_cv;
    std::condition_variable_any done_cv;
    std::deque<Work> queue;
    // PERF-050
    std::deque<Work> urgent;
    std::atomic<bool> has_urgent{};
    struct FastJob {
        Work run;
        u64 after;
    };
    void RunFast();
    std::deque<FastJob> fast; // PERF-GT7-398
    std::atomic<u64> fast_after{~u64{0}}; ///< the first one's `after`; ~0: none
    u64 fast_pushed{};
    u64 fast_finished{};
    u64 fast_ran{};
    std::atomic<bool> has_work{}; ///< PERF-GTS-382: jobs are queued (the recorder looks before sleeping)
    bool exclusive{};
    bool recorder_callback_running{}; // an urgent job or the idle hook is using the caches
    u64 pushed{};
    u64 finished{};
    // The command thread writes the one per job, the recorder the other: each its own cache line.
    alignas(64) std::atomic<u64> pushed_jobs{};
    alignas(64) std::atomic<u64> finished_jobs{};
    alignas(64) bool recorder_waiting{}; // PERF-GT7-858: read at each push, not on the line the recorder writes at each job
    const size_t max_pending;
    std::atomic<std::thread::id> recorder_id{};
    std::function<void()> thread_init;
    const std::function<void()> idle_hook; // D5
    Stats stats{};
    std::jthread recorder;
    std::mutex idle_mutex; // DIAG-114
    std::array<Idle, 512> idle_ring{};
    u32 idle_next{};
    alignas(64) Common::LeanMutex returned_mutex; // PERF-GT7-722
    std::vector<Work> returned;                   ///< under returned_mutex
    std::atomic<bool> has_returned{};             ///< written under returned_mutex
};

} // namespace AmdGpu
