// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <map>
#include <unordered_map>
#include <utility>
#include <vector>

#include <immintrin.h>
#include <string>
#include <fmt/format.h>
#include "common/light_wait.h"
#include "common/slow_stage.h"
#include "common/read_once.h"
#include "common/logging/log.h"
#include "common/nvtx.h"
#include "common/perf_monitor.h"
#include "common/recorder_mutex.h"
#include "common/scope_exit.h"
#ifdef _WIN32
#include <windows.h>
#endif
#include "common/thread.h"
#include "common/native_thread_priority.h"
#include "video_core/renderer_vulkan/vk_command_stream.h"
#include "video_core/buffer_cache/direct_memory.h"
#include "video_core/amdgpu/draw_pipe.h"
#include "ryty_gpu/ryty_vr_times.h"
#include "ryty_gpu/ryty_vr_ab.h"
#include "ryty_gpu/ryty_vr.h"

#ifdef RYTY_GPU
namespace Vulkan {
bool NativeModeRequested(); // NAT-100 (vk_rasterizer_native.cpp)
}
#endif

namespace AmdGpu {

namespace {
u64 MicrosecondsSince(std::chrono::steady_clock::time_point start) {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(
                                std::chrono::steady_clock::now() - start)
                                .count());
}
} // namespace

#ifdef SHADGT_DIAGNOSTICS
namespace RecorderParts {
namespace {
thread_local bool t_running = false;
thread_local Part t_part = Part::Jobs;
thread_local std::chrono::steady_clock::time_point t_since{};
thread_local std::array<u64, PartCount> t_ns{};

void Charge(std::chrono::steady_clock::time_point now) {
    t_ns[static_cast<u32>(t_part)] +=
        std::chrono::duration_cast<std::chrono::nanoseconds>(now - t_since).count();
    t_since = now;
}
} // namespace

Running::Running() noexcept : active{On() && !t_running} {
    if (active) {
        t_running = true;
        t_part = Part::Jobs;
        t_since = std::chrono::steady_clock::now();
    }
}

Running::~Running() {
    if (active) {
        Charge(std::chrono::steady_clock::now());
        t_running = false;
    }
}

void Scope::Enter(Part part) noexcept {
    active = t_running;
    if (active) {
        Charge(std::chrono::steady_clock::now());
        previous = t_part;
        t_part = part;
    }
}

void Scope::Leave() noexcept {
    Charge(std::chrono::steady_clock::now());
    t_part = previous;
}

std::array<u64, PartCount> Take() {
    if (t_running) {
        Charge(std::chrono::steady_clock::now());
    }
    return std::exchange(t_ns, {});
}
} // namespace RecorderParts
#endif

DrawPipe::DrawPipe(std::function<void()> thread_init_, size_t max_pending_,
                   std::function<void()> idle_hook_)
    : max_pending{max_pending_}, thread_init{std::move(thread_init_)},
      idle_hook{std::move(idle_hook_)} {
    recorder = std::jthread{[this](std::stop_token stop) { Run(stop); }};
    // Push and Drain may need the recorder's id (OnRecorderThread) as soon as this returns.
    while (recorder_id.load(std::memory_order_acquire) == std::thread::id{}) {
        std::this_thread::yield();
    }
    // PERF-067: the buffer stage thread does each draw's buffer work ahead of the recorder.
    // -DisablePerf 74 keeps it off.
    // D9: on by default with the direct renderer (its recorder obtains far fewer buffers, so the
    // stage's plans are rarely refused: Tokyo rain 45.2 fps vs 43.4); =0 turns it off.
    const char* stage_env = std::getenv("SHADGT_BUFFER_STAGE");
    bool stage_wanted = stage_env && *stage_env ? stage_env[0] == '1'
                                                : VideoCore::DirectMemory::Enabled();
#ifdef RYTY_GPU
    stage_wanted = stage_wanted && !Vulkan::NativeModeRequested(); // NAT-100
#endif
    if (stage_wanted && Common::PerfFeatureEnabled(74)) {
        stage_enabled = true;
        if (const char* workers_env = std::getenv("SHADGT_STAGE_WORKERS")) {
            worker_count = static_cast<u32>(std::clamp(std::atoi(workers_env), 1, 4));
        }
        if (worker_count > 1) {
            for (u32 i = 0; i < worker_count; ++i) {
                workers.emplace_back([this, i](std::stop_token stop) { RunWorker(stop, i); });
            }
            stage = std::jthread{[this](std::stop_token stop) { RunDispatcher(stop); }};
        } else {
            stage = std::jthread{[this](std::stop_token stop) { RunStage(stop); }};
        }
    }
}

DrawPipe::~DrawPipe() {
    Drain();
    if (stage_enabled) {
        stage.request_stop();
        {
            std::scoped_lock lk{stage_mutex};
            stage_cv.notify_all();
        }
        stage.join();
        for (auto& worker : workers) {
            worker.request_stop();
        }
        {
            std::scoped_lock lk{work_mutex};
            work_items_cv.notify_all();
        }
        workers.clear();
    }
    recorder.request_stop();
    {
        std::scoped_lock lk{mutex};
        work_cv.notify_all();
    }
    recorder.join();
}

void DrawPipe::Push(Work&& work) {
    Push(std::move(work), JobKind::Barrier);
}

void DrawPipe::HandBack(std::vector<Work>& done) {
    bool taken = false;
    {
        std::scoped_lock lk{returned_mutex};
        if (returned.size() < MaxReturned) {
            for (Work& work : done) {
                returned.push_back(std::move(work));
            }
            has_returned.store(true, std::memory_order_relaxed);
            taken = true;
        }
    }
    if (!taken) {
        for (Work& work : done) {
            work();
        }
    }
    done.clear();
}

void DrawPipe::RunReturned() {
    static thread_local std::vector<Work> works; // its memory goes round with that of `returned`
    if (works.empty()) {
        if (!has_returned.load(std::memory_order_relaxed)) {
            return;
        }
        std::scoped_lock lk{returned_mutex};
        has_returned.store(false, std::memory_order_relaxed);
        works.swap(returned);
    }
    // A few with each push: after a wait of this thread thousands may lie here, and the recorder has run dry.
    for (size_t n = 0; n < ReturnedAPush && !works.empty(); ++n) {
        works.back()();
        works.pop_back();
    }
}

void DrawPipe::Push(Work&& work, JobKind kind, Prepare&& prepare, Work&& order) {
    RunReturned(); // PERF-GT7-722: no lock of the pipe is held here
    static const unsigned slow_ns = Common::SlowSetting("SHADGT_SLOW_DECODER"); // DIAG-GT7-322
    if (slow_ns) [[unlikely]] {
        Common::SpinFor(std::chrono::nanoseconds{slow_ns});
    }
    if (stage_enabled) {
        {
            std::scoped_lock lk{mutex};
            exclusive = false;
            ++pushed;
            pushed_jobs.store(pushed, std::memory_order_release);
            ++stats.pushed;
        }
        std::scoped_lock lk{stage_mutex};
        if (kind == JobKind::Barrier) {
            // DIAG-069: which jobs make the stage wait for the recorder, every 2 s.
            ++barrier_tags[push_tag ? push_tag : "untagged"];
            const auto now = std::chrono::steady_clock::now();
            if (barrier_tags_since == std::chrono::steady_clock::time_point{}) {
                barrier_tags_since = now;
            } else if (now - barrier_tags_since >= std::chrono::seconds{2}) {
                std::string line;
                for (const auto& [tag, count] : barrier_tags) {
                    line += fmt::format(" {}={}", tag, count);
                }
                LOG_WARNING(Render, "DIAG-069: buffer stage barriers in 2 s:{}", line);
                barrier_tags.clear();
                barrier_tags_since = now;
            }
        }
        push_tag = nullptr;
        stage_queue.push_back(
            StageJob{std::move(work), std::move(prepare), kind, std::move(order)});
        stage_cv.notify_one();
        return;
    }
    std::unique_lock lk{mutex};
    exclusive = false;
    ++pushed;
    pushed_jobs.store(pushed, std::memory_order_release);
    ++stats.pushed;
#ifdef RYGT_VR_DEV
    if (pushed % 128 == 0) RYVR_TIME('s', pushed); // DIAG-GT7-759
#endif
    if (queue.size() >= max_pending) {
        RYVR_TIME('o', pushed);
        ++stats.push_waits;
        done_cv.wait(lk, [this] { return queue.size() < max_pending; });
    }
    queue.push_back(std::move(work));
    has_work.store(true, std::memory_order_release); // PERF-GTS-382
    stats.max_queued = std::max(stats.max_queued, queue.size());
    if (recorder_waiting) {
        work_cv.notify_one();
    }
}

void DrawPipe::Forward(Work&& work) {
    std::unique_lock lk{mutex};
    if (queue.size() >= max_pending) {
        ++stats.push_waits;
        done_cv.wait(lk, [this] { return queue.size() < max_pending; });
    }
    queue.push_back(std::move(work));
    has_work.store(true, std::memory_order_release); // PERF-GTS-382
    stats.max_queued = std::max(stats.max_queued, queue.size());
    if (recorder_waiting) {
        work_cv.notify_one();
    }
}

void DrawPipe::WaitFinished(u64 jobs) {
    // A short spin (the recorder is often about to finish), then the stage sleeps until the
    // recorder has finished the job (it wakes the stage when one waits).
    for (u32 spins = 0; spins < 256; ++spins) {
        if (finished_jobs.load(std::memory_order_acquire) >= jobs) {
            return;
        }
        _mm_pause();
    }
    std::unique_lock lk{stage_wait_mutex};
    stage_wait_target.store(jobs); // seq_cst: against the recorder's count and load
#ifdef _WIN32
    FlushProcessWriteBuffers(); // PERF-GT7-420
#endif
    stage_wait_cv.wait(lk, [&] { return finished_jobs.load() >= jobs; });
    stage_wait_target.store(0, std::memory_order_release);
}

void DrawPipe::RunStage(std::stop_token stop) {
    Common::SetCurrentThreadName("shadGT:GpuBufferStage");
    Common::PreferPerformanceCores(); // PERF-088
    // The stage keeps at most this many jobs ahead of the recorder: what it prepares is
    // committed to rings that are reused once the GPU passes the tick they were taken in.
    constexpr u64 MaxLead = 256;
    while (true) {
        StageJob job;
        {
            const auto idle_start = std::chrono::steady_clock::now();
            std::unique_lock lk{stage_mutex};
            stage_cv.wait(lk, stop, [this] { return !stage_queue.empty(); });
            stage_idle_us.fetch_add(MicrosecondsSince(idle_start), std::memory_order_relaxed);
            if (stage_queue.empty()) {
                return; // stopped
            }
            job = std::move(stage_queue.front());
            stage_queue.pop_front();
        }
        if (forwarded > MaxLead) {
            const auto lead_start = std::chrono::steady_clock::now();
            WaitFinished(forwarded - MaxLead);
            stage_lead_us.fetch_add(MicrosecondsSince(lead_start), std::memory_order_relaxed);
        }
        bool sync = job.kind == JobKind::Barrier;
        if (sync) {
            stage_barriers.fetch_add(1, std::memory_order_relaxed);
        }
        if (job.prepare) {
            Common::Nvtx::Scope nvtx{"buffer stage"}; // DIAG-056
            const auto prepare_start = std::chrono::steady_clock::now();
            if (job.order) {
                job.order();
            }
            sync |= !job.prepare();
            stage_prepare_us.fetch_add(MicrosecondsSince(prepare_start), std::memory_order_relaxed);
            stage_prepared.fetch_add(1, std::memory_order_relaxed);
        }
        Forward(std::move(job.run));
        ++forwarded;
        if (sync) {
            // The jobs after this one see what it changes only once the recorder ran it.
            stage_syncs.fetch_add(1, std::memory_order_relaxed);
            const auto sync_start = std::chrono::steady_clock::now();
            WaitFinished(forwarded);
            stage_sync_us.fetch_add(MicrosecondsSince(sync_start), std::memory_order_relaxed);
        }
    }
}

std::vector<DrawPipe::Idle> DrawPipe::RecentIdle() {
    std::scoped_lock lk{idle_mutex};
    std::vector<Idle> out;
    const u32 count = std::min<u32>(idle_next, idle_ring.size());
    for (u32 i = idle_next - count; i != idle_next; ++i) {
        out.push_back(idle_ring[i % idle_ring.size()]);
    }
    return out;
}

void DrawPipe::RunWorker(std::stop_token stop, u32 index) {
    Common::SetCurrentThreadName(fmt::format("shadGT:GpuStageWorker{}", index).c_str());
    Common::PreferPerformanceCores();
    bool initialized = false;
    while (true) {
        InFlight* item;
        {
            std::unique_lock lk{work_mutex};
            work_items_cv.wait(lk, stop, [this] { return !work_items.empty(); });
            if (work_items.empty()) {
                return; // stopped
            }
            item = work_items.front();
            work_items.pop_front();
        }
        if (!initialized && worker_init) {
            worker_init(index); // set once the rasterizer exists
            initialized = true;
        }
        const auto prepare_start = std::chrono::steady_clock::now();
        item->ok = item->job.prepare();
        stage_prepare_us.fetch_add(MicrosecondsSince(prepare_start), std::memory_order_relaxed);
        stage_prepared.fetch_add(1, std::memory_order_relaxed);
        {
            std::scoped_lock lk{stage_mutex};
            item->done.store(true, std::memory_order_release);
            stage_cv.notify_all();
        }
    }
}

void DrawPipe::ForwardReady() {
    // Dispatcher: the prepared jobs at the front go to the recorder, in order.
    while (!window.empty() && window.front()->done.load(std::memory_order_acquire)) {
        auto item = std::move(window.front());
        window.pop_front();
        Forward(std::move(item->job.run));
        ++forwarded;
        if (!item->ok) {
            // The jobs after a refused plan see what the recorder does for it only once it ran
            // it: their plans are made again then.
            stage_syncs.fetch_add(1, std::memory_order_relaxed);
            const auto sync_start = std::chrono::steady_clock::now();
            WaitFinished(forwarded);
            stage_sync_us.fetch_add(MicrosecondsSince(sync_start), std::memory_order_relaxed);
            RedoWindow();
        }
    }
}

void DrawPipe::RedoWindow() {
    if (worker_init) {
        worker_init(0); // the dispatcher redoes plans with worker 0's rings (idle meanwhile)
    }
    for (auto& item : window) {
        if (!item->done.load(std::memory_order_acquire)) {
            std::unique_lock lk{stage_mutex};
            stage_cv.wait(lk, [&] { return item->done.load(std::memory_order_acquire); });
        }
    }
    for (auto& item : window) {
        const auto prepare_start = std::chrono::steady_clock::now();
        item->ok = item->job.prepare();
        stage_prepare_us.fetch_add(MicrosecondsSince(prepare_start), std::memory_order_relaxed);
        if (!item->ok) {
            break; // the jobs after it are made again once this one is recorded
        }
    }
}

void DrawPipe::RunDispatcher(std::stop_token stop) {
    Common::SetCurrentThreadName("shadGT:GpuBufferStage");
    Common::PreferPerformanceCores();
    constexpr u64 MaxLead = 256;
    const size_t max_window = 16 * worker_count;
    while (true) {
        ForwardReady();
        StageJob job;
        {
            const auto idle_start = std::chrono::steady_clock::now();
            std::unique_lock lk{stage_mutex};
            stage_cv.wait(lk, stop, [&] {
                return (!stage_queue.empty() && window.size() < max_window) ||
                       (!window.empty() && window.front()->done.load(std::memory_order_acquire));
            });
            stage_idle_us.fetch_add(MicrosecondsSince(idle_start), std::memory_order_relaxed);
            if (stop.stop_requested() && stage_queue.empty() && window.empty()) {
                return;
            }
            if (stage_queue.empty() || window.size() >= max_window) {
                continue; // a prepared job to forward
            }
            job = std::move(stage_queue.front());
            stage_queue.pop_front();
        }
        if (job.kind == JobKind::Barrier || !job.prepare) {
            // Everything before it goes to the recorder first; a barrier is then waited for.
            while (!window.empty()) {
                if (!window.front()->done.load(std::memory_order_acquire)) {
                    std::unique_lock lk{stage_mutex};
                    stage_cv.wait(lk, [&] {
                        return window.front()->done.load(std::memory_order_acquire);
                    });
                }
                ForwardReady();
            }
            const bool sync = job.kind == JobKind::Barrier;
            if (sync) {
                stage_barriers.fetch_add(1, std::memory_order_relaxed);
            }
            Forward(std::move(job.run));
            ++forwarded;
            if (sync) {
                stage_syncs.fetch_add(1, std::memory_order_relaxed);
                const auto sync_start = std::chrono::steady_clock::now();
                WaitFinished(forwarded);
                stage_sync_us.fetch_add(MicrosecondsSince(sync_start), std::memory_order_relaxed);
            }
            continue;
        }
        if (forwarded > MaxLead) {
            const auto lead_start = std::chrono::steady_clock::now();
            WaitFinished(forwarded - MaxLead);
            stage_lead_us.fetch_add(MicrosecondsSince(lead_start), std::memory_order_relaxed);
        }
        if (job.order) {
            job.order();
        }
        auto item = std::make_unique<InFlight>();
        item->job = std::move(job);
        InFlight* raw = item.get();
        window.push_back(std::move(item));
        {
            std::scoped_lock lk{work_mutex};
            work_items.push_back(raw);
        }
        work_items_cv.notify_one();
    }
}

bool DrawPipe::QueueIdle() {
    std::scoped_lock lk{mutex};
    return finished == pushed && fast_finished == fast_pushed && !recorder_callback_running;
}

void DrawPipe::Drain() {
    if (OnRecorderThread()) {
        return;
    }
    std::unique_lock lk{mutex};
    ++stats.drains;
    if (finished == pushed && fast_finished == fast_pushed && !recorder_callback_running) {
        exclusive = true;
        return;
    }
    ++stats.drains_that_waited;
#ifndef NDEBUG
    const auto start = std::chrono::steady_clock::now(); // PERF-SGT-025: the report's only
#endif
    const u64 target = pushed;
    const u64 fast_target = fast_pushed;
    done_cv.wait(lk, [this, target, fast_target] {
        return finished >= target && fast_finished >= fast_target && !recorder_callback_running;
    });
    exclusive = true;
#ifndef NDEBUG
    stats.drain_wait_us += MicrosecondsSince(start);
#endif
}

void DrawPipe::PushUrgent(Work&& work) {
    std::scoped_lock lk{mutex};
    urgent.push_back(std::move(work));
    has_urgent.store(true, std::memory_order_release);
    work_cv.notify_all();
}

void DrawPipe::PushFast(Work&& work, u64 after) {
    std::scoped_lock lk{mutex};
    exclusive = false;
    ++fast_pushed;
    if (fast.empty()) {
        fast_after.store(after, std::memory_order_release);
    }
    fast.push_back({std::move(work), after});
    has_work.store(true, std::memory_order_release); // ends the recorder's look for work
    if (recorder_waiting) {
        work_cv.notify_one();
    }
}

void DrawPipe::RunFast() {
    while (finished_jobs.load(std::memory_order_relaxed) >= fast_after.load(std::memory_order_acquire)) {
        Work work;
        {
            std::scoped_lock lk{mutex};
            if (fast.empty() || fast.front().after > finished_jobs.load(std::memory_order_relaxed)) {
                return;
            }
            work = std::move(fast.front().run);
            fast.pop_front();
            fast_after.store(fast.empty() ? ~u64{0} : fast.front().after, std::memory_order_release);
        }
        ++t_recorder_jobs; // FEAT-SGT-094: no two draws stand side by side with this one between them
        work();
#ifdef RYTY_GPU
        Vulkan::CommandRing::PublishThread(); // as for a batch (FIX-GT7-748): a job may leave its commands held since PERF-GT7-834
#endif
        ++fast_ran;
        std::scoped_lock lk{mutex};
        ++fast_finished;
        done_cv.notify_all();
    }
}

void DrawPipe::RunUrgent() {
    if (!has_urgent.load(std::memory_order_acquire)) {
        return;
    }
    std::deque<Work> jobs;
    {
        std::scoped_lock lk{mutex};
        if (exclusive || urgent.empty()) {
            return;
        }
        jobs.swap(urgent);
        has_urgent.store(false, std::memory_order_relaxed);
        recorder_callback_running = true;
    }
    for (auto& job : jobs) {
        job();
    }
    std::scoped_lock lk{mutex};
    recorder_callback_running = false;
    done_cv.notify_all();
}

void DrawPipe::RunUrgentIfExclusive() {
    if (!has_urgent.load(std::memory_order_acquire)) {
        return;
    }
    std::deque<Work> jobs;
    {
        std::scoped_lock lk{mutex};
        if (!exclusive || urgent.empty()) {
            return;
        }
        jobs.swap(urgent);
        has_urgent.store(false, std::memory_order_relaxed);
    }
    for (auto& job : jobs) {
        job();
    }
}

void DrawPipe::ReleaseExclusive() {
    std::scoped_lock lk{mutex};
    if (std::exchange(exclusive, false) && recorder_waiting) {
        work_cv.notify_one();
    }
}

DrawPipe::Stats DrawPipe::TakeStats() {
    std::scoped_lock lk{mutex};
    Stats taken = stats;
    taken.stage_prepared = stage_prepared.exchange(0);
    taken.stage_syncs = stage_syncs.exchange(0);
    taken.stage_barriers = stage_barriers.exchange(0);
    taken.stage_idle_us = stage_idle_us.exchange(0);
    taken.stage_prepare_us = stage_prepare_us.exchange(0);
    taken.stage_lead_us = stage_lead_us.exchange(0);
    taken.stage_sync_us = stage_sync_us.exchange(0);
    stats = {};
    return taken;
}

#ifdef RYGT_VR_DEV
struct JobCost {
    u64 jobs = 0, ticks = 0;
    void Add(u64 t) { ++jobs, ticks += t; }
};
static std::unordered_map<u64, JobCost> job_kinds; // the recorder's thread only

// DIAG-GT7-878 (RYGT_TEST_ANEW=1): the draws the repeat test never sees, by programs and target size, with what each
// costs the recorder (its whole job) and how many are the draw before with other user data.
static void NoteAnew(u64 ticks) {
    struct Cost {
        JobCost all{}, same{};
        u64 pieces = 0;
        void Add(u32 what, u64 t) {
            all.Add(t);
            if (what & AnewDraw::AsBefore) same.Add(t);
            pieces += (what & AnewDraw::OtherPiece) != 0;
        }
    };
    static std::map<std::array<u64, 7>, Cost> draws;
    static std::array<Cost, 5> kinds{};
    static auto since = std::chrono::steady_clock::now();
    const u32 kind = std::min(g_anew.what & 7, 4u);
    const auto& p = g_anew.programs;
    draws[{u64{kind} << 2 | u64{g_anew.indexed} << 1 | u64{g_anew.lds}, u64{g_job_width} << 32 | g_job_height, p[0], p[1], p[2], p[3], p[4]}]
        .Add(g_anew.what, ticks);
    kinds[kind].Add(g_anew.what, ticks);
    const auto now = std::chrono::steady_clock::now();
    if (now - since < std::chrono::seconds{10}) return;
    const double s = std::chrono::duration<double>(now - since).count();
    since = now;
    static constexpr std::array<const char*, 5> names{"?", "geometry", "tessellated", "quads", "other"};
    const auto cost = [&](const Cost& c) { // ticks / 4.3: ns, as in [jobs]
        return fmt::format("{:.0f}/s {:.0f} ns {:.2f} ms/s, as before {:.0f} % {:.2f} ms/s, other piece {:.0f} %", c.all.jobs / s,
                           double(c.all.ticks) / c.all.jobs / 4.3, c.all.ticks / 4.3e6 / s, 100.0 * c.same.jobs / c.all.jobs,
                           c.same.ticks / 4.3e6 / s, 100.0 * c.pieces / c.all.jobs);
    };
    for (u32 i = 1; i < kinds.size(); ++i) {
        if (kinds[i].all.jobs) std::fprintf(stderr, "[anew] all %s: %s\n", names[i], cost(kinds[i]).c_str());
    }
    std::vector<std::pair<std::array<u64, 7>, Cost>> sorted(draws.begin(), draws.end());
    std::ranges::sort(sorted, [](const auto& a, const auto& b) { return a.second.all.ticks > b.second.all.ticks; });
    if (sorted.size() > 20) sorted.resize(20);
    for (const auto& [key, c] : sorted) {
        std::fprintf(stderr, "[anew]   %s%s%s %ux%u vs %llx ps %llx gs %llx hs %llx ds %llx: %s\n", names[key[0] >> 2],
                     key[0] & 2 ? " indexed" : "", key[0] & 1 ? " lds" : "", u32(key[1] >> 32), u32(key[1]),
                     (unsigned long long)key[5], (unsigned long long)key[2], (unsigned long long)key[6],
                     (unsigned long long)key[3], (unsigned long long)key[4], cost(c).c_str());
    }
    draws.clear();
    kinds = {};
}
#endif

void DrawPipe::Run(std::stop_token stop) {
    SCOPE_EXIT { Common::UpdateCoreOwner(1, false); };
    const Common::RecorderMutex::Owner lock_owner; // PERF-GT7-722
#ifdef RYTY_GPU
    Common::NativeThreadPriority native_priority;
#endif
    if (thread_init) {
        thread_init();
    }
    Common::PreferPerformanceCores(); // PERF-088
    Common::ClaimRendererCore(Common::RendererCore::Recorder); // PERF-SGT-301
    recorder_id.store(std::this_thread::get_id(), std::memory_order_release);
    // PERF-088: on which kind of core the recorder ran its jobs, every 10 s.
    std::array<u64, 2> core_jobs{};
    auto core_since = std::chrono::steady_clock::now();

    std::deque<Work> batch;
    std::vector<Work> done_works; // PERF-GT7-722
    done_works.reserve(ReturnedTogether);
    [[maybe_unused]] u32 priority_turns = 0;
    while (true) {
#ifdef RYTY_GPU
        if ((priority_turns++ & 255) == 0) { // PERF-GT7-305: it asks the system each time
            native_priority.Update(Vulkan::NativeModeRequested() && Common::NativeCpuPriorityRequested());
        }
#endif
        {
            RecorderParts::Running running; // DIAG-GT7-005
            RunUrgent();
            RunFast();
        }
#ifdef RYTY_GPU
        // A draw kept back at the end of the last batch stays so only while a job is here: the pipe is not idle then.
        const bool hand_over_later = Vulkan::CommandRing::ThreadExpectsMore() && has_work.load(std::memory_order_acquire);
#else
        const bool hand_over_later = false;
#endif
        if (!hand_over_later) Vulkan::CommandRing::PublishThread(); // PERF-GT7-414: before anything below can wait
        {
            std::unique_lock lk{mutex};
            if (hand_over_later && queue.empty()) Vulkan::CommandRing::PublishThread(); // nothing came after all
            if (idle_hook && queue.empty()) {
                // The hook can submit to the same scheduler as a caller that drained the pipe.
                // If the caller got the caches first, it may release them without pushing a job.
                if (exclusive) {
                    recorder_waiting = true;
                    work_cv.wait(lk, [&] { return !exclusive || stop.stop_requested(); });
                    recorder_waiting = false;
                }
                if (queue.empty() && !stop.stop_requested()) {
                    recorder_callback_running = true;
                    lk.unlock();
                    {
                        RecorderParts::Running running; // DIAG-GT7-005
                        idle_hook(); // D5, PERF-GT7-008
                        Vulkan::CommandRing::PublishThread();
                    }
                    lk.lock();
                    recorder_callback_running = false;
                    done_cv.notify_all();
                }
            }
            // PERF-GTS-382 (SHADGT_RECORDER_SPIN_US, default 100; 0 = sleep at once as before):
            // the recorder slept the moment it ran dry, and the next push had to wake it with
            // a system call. With the recorder about 65% busy in a race that was most pushes:
            // 68% of the command processor's samples were in Push, 83% of them in the kernel,
            // and that thread ran at 90% of a core. It now looks for work a short while first.
            static const u64 spin_us = [] {
                const char* env = std::getenv("SHADGT_RECORDER_SPIN_US");
                return env && *env ? std::strtoull(env, nullptr, 10) : u64{100};
            }();
            [[maybe_unused]] const bool ran_dry = queue.empty();
            if (ran_dry) RYVR_TIME('q', finished_jobs.load(std::memory_order_relaxed));
            if (queue.empty() && spin_us != 0 && !stop.stop_requested()) {
                lk.unlock();
                const auto until =
                    std::chrono::steady_clock::now() + std::chrono::microseconds{spin_us};
                u32 turns = 0;
                while (!has_work.load(std::memory_order_acquire) &&
                       !has_urgent.load(std::memory_order_acquire)) {
                    const u32 worth = Common::LightPause(has_work, false); // PERF-GT7-314
                    if (((++turns & 63) == 0 || worth > 1) && std::chrono::steady_clock::now() >= until) break;
                }
                lk.lock();
            }
            if (queue.empty()) {
                has_work.store(false, std::memory_order_relaxed);
                recorder_waiting = true;
#ifndef NDEBUG
                const auto idle_from = std::chrono::steady_clock::now(); // DIAG-114
#endif
                work_cv.wait(lk, [&] {
                    return !queue.empty() || !fast.empty() || (!urgent.empty() && !exclusive) ||
                           stop.stop_requested();
                });
                recorder_waiting = false;
#ifndef NDEBUG
                // DIAG-114 (PERF-SGT-025: read only by debug reports, so not in Release)
                const auto idle_to = std::chrono::steady_clock::now();
                if (idle_to - idle_from > std::chrono::microseconds{50}) {
                    std::scoped_lock idle_lk{idle_mutex};
                    idle_ring[idle_next++ % idle_ring.size()] = {idle_from, idle_to};
                }
#endif
            }
            if (queue.empty()) {
                if ((!urgent.empty() || !fast.empty()) && !stop.stop_requested()) {
                    continue; // urgent or fast work only
                }
                return; // Stopped with nothing left to do.
            }
            if (ran_dry) RYVR_TIME('Q', finished_jobs.load(std::memory_order_relaxed));
            // Take what is queued now; new work keeps queueing behind it meanwhile.
            batch.swap(queue);
            has_work.store(false, std::memory_order_release); // PERF-GTS-382 (under the lock)
            if (batch.size() >= max_pending) {
                done_cv.notify_all(); // A producer may wait for space.
            }
        }
        Common::UpdateCoreOwner(1, true); // PERF-GT7-048
#ifdef RYGT_VR_DEV
        const auto batch_from = std::chrono::steady_clock::now(); // DIAG-GT7-390: working time a job, waits left out
#endif
#ifndef NDEBUG
        const auto start = std::chrono::steady_clock::now(); // PERF-SGT-025: the report's only
#endif
        u64 ran = 0;
        Common::Nvtx::Scope nvtx{"recording"}; // DIAG-056
        RecorderParts::Running running;        // DIAG-GT7-005
        while (!batch.empty()) {
            RunFast(); // PERF-GT7-398: all of it that was pushed before this job
            Work work = std::move(batch.front());
            batch.pop_front();
            // PERF-GT7-124 (SHADGT_JOB_PREFETCH=0 off): the next job's captures were written by the
            // command thread on another core: the register delta, the extents and the selected
            // pipeline with each stage's user data, about 1 KB. Asked for now, they arrive
            // while this job is recorded; their first reads were ~8% of the recorder's busy
            // time in a 20-car race (the job itself, InstallDrawStages and the selection's move).
            static constinit Common::ReadOnce<bool> prefetch_next_once;
            const bool prefetch_next = prefetch_next_once([] {
                const char* env = std::getenv("SHADGT_JOB_PREFETCH");
                return !(env && env[0] == '0');
            });
            // PERF-GT7-126: the job after it gets its captures asked for too, so that by the
            // time it is next, its hints (the selection and the register delta, behind
            // pointers since PERF-GT7-125) can be read and asked for in turn.
            if (prefetch_next && batch.size() > 2) {
                // PERF-GT7-424: one job earlier than that; a repeat takes a microsecond.
                batch[2].Prefetch(512);
                batch[1].PrefetchHints();
            } else if (prefetch_next && !batch.empty()) {
                if (batch.size() > 1) {
                    batch[1].Prefetch(512);
                } else {
                    batch.front().Prefetch(512);
                }
                batch.front().PrefetchHints();
            }
            ++t_recorder_jobs; // FEAT-SGT-094
            static Common::SlowStage slow{Common::SlowSetting("SHADGT_SLOW_RECORDER")}; // DIAG-GT7-322
            slow.Begin();
#ifdef RYGT_VR_DEV
            g_job_kind = 0;
            g_anew.what = 0;
            const u64 tsc = __rdtsc();
#endif
            work();
#ifdef RYGT_VR_DEV
            const u64 ticks = __rdtsc() - tsc;
            job_kinds[g_job_kind == 0 ? 0 : u64{g_job_kind} << 32 | g_job_width << 16 | g_job_height].Add(ticks);
            if (g_anew.what != 0) NoteAnew(ticks);
#endif
            slow.End();
            ++ran;
#ifndef NDEBUG
            // PERF-088 (PERF-SGT-025: a processor-number call per job, for a report only)
            if (const int fast = Common::CurrentCoreIsFast(); fast >= 0) {
                ++core_jobs[fast];
            }
#endif
            // PERF-GT7-420: only this thread writes it, and no fence: who waits has every processor do one
            // between giving its target and its last look (WaitFinished).
#ifdef _WIN32
            const u64 done = finished_jobs.load(std::memory_order_relaxed) + 1;
#ifdef RYGT_VR_DEV
            if (done % 64 == 0) RYVR_TIME('J', done); // DIAG-GT7-759
#endif
            finished_jobs.store(done, std::memory_order_release);
            std::atomic_signal_fence(std::memory_order_seq_cst);
#else
            const u64 done = finished_jobs.fetch_add(1) + 1;
#endif
            if (const u64 target = stage_enabled ? stage_wait_target.load() : 0; // PERF-GT7-858: it lies beside the pipe's mutex
                target != 0 && done >= target) {
                std::scoped_lock lk{stage_wait_mutex};
                stage_wait_cv.notify_all();
            }
            // PERF-GT7-722: freeing a job took four locked lists and its pipeline's count, all on lines the
            // command thread had written last (4 % of this thread). That thread does it now, 16 at a time.
            if (work.RunsAgain()) {
                done_works.push_back(std::move(work));
                if (done_works.size() >= ReturnedTogether) {
                    HandBack(done_works);
                }
            }
            RunUrgent();
        }
#ifndef NDEBUG
        if (const auto now = std::chrono::steady_clock::now();
            now - core_since >= std::chrono::seconds{10} && core_jobs[0] + core_jobs[1] != 0) {
            LOG_WARNING(Render, "PERF-088: recorder jobs in 10 s: {} on fast cores, {} on slow cores",
                        core_jobs[1], core_jobs[0]);
            core_jobs = {};
            core_since = now;
        }
#endif
#ifdef RYGT_VR_DEV
        {
            static std::array<std::pair<u64, u64>, 10> seconds{}; // jobs, ns
            static size_t second = 0;
            static auto since = batch_from;
            const auto now = std::chrono::steady_clock::now();
            Vulkan::RytyVr::Ab::Step(u64(std::chrono::nanoseconds(now.time_since_epoch()).count()), ran,
                                     u64(std::chrono::nanoseconds(now - batch_from).count()), Vulkan::RytyVr::InStereo());
            seconds[second].first += ran;
            seconds[second].second += u64(std::chrono::nanoseconds(now - batch_from).count());
            if (now - since >= std::chrono::seconds{1}) {
                since = now;
                if (++second == seconds.size()) {
                    std::string text;
                    for (const auto& [jobs, ns] : seconds) {
                        text += " " + std::to_string(jobs ? ns / jobs : 0) + "/" + std::to_string(jobs / 1000) + "k/" + std::to_string(ns / 10000000);
                    }
                    std::fprintf(stderr, "[vr] recorder, ns a job/jobs/%% busy, in each second:%s\n", text.c_str());
                    u64 all = 1;
                    for (const auto& [key, kind] : job_kinds) all += kind.ticks;
                    std::vector<std::pair<u64, JobCost>> sorted(job_kinds.begin(), job_kinds.end());
                    std::ranges::sort(sorted, [](const auto& a, const auto& b) { return a.second.ticks > b.second.ticks; });
                    if (sorted.size() > 24) sorted.resize(24);
                    text.clear();
                    for (const auto& [key, kind] : sorted) {
                        text += fmt::format(" {}{}x{} {:.1f}% {}/s {:.0f};", "odrc"[key >> 32 & 3], key >> 16 & 0xffff, key & 0xffff,
                                            100.0 * kind.ticks / all, kind.jobs / 10, double(kind.ticks) / kind.jobs / 4.3);
                    }
                    std::fprintf(stderr, "[jobs]%s\n", text.c_str());
                    static u64 locks_before = 0; // DIAG-GT7-722: each costs a fence on every processor
                    const u64 locks = Common::RecorderMutex::OthersLocks();
                    std::fprintf(stderr, "[lock] other threads took the renderer's lock %llu times a second\n",
                                 static_cast<unsigned long long>((locks - std::exchange(locks_before, locks)) / 10));
                    job_kinds.clear();
                    seconds = {};
                    second = 0;
                }
            }
        }
#endif
#ifdef RYTY_GPU
        // PERF-GT7-714: the draw just recorded may be the left eye's, the right one's on its way here: a moment for it.
        // FIX-GT7-748: before the batch counts as finished. After that a thread that drained the pipe may write to the same
        // ring, and what this one published then could take the ring's head back.
        if (Vulkan::CommandRing::ThreadExpectsMore()) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds{5};
            while (!has_work.load(std::memory_order_acquire) && !has_urgent.load(std::memory_order_acquire) &&
                   !stop.stop_requested() && std::chrono::steady_clock::now() < until) {
                _mm_pause();
            }
        }
        if (!(Vulkan::CommandRing::ThreadExpectsMore() && has_work.load(std::memory_order_acquire))) Vulkan::CommandRing::PublishThread();
#endif
        std::scoped_lock lk{mutex};
        finished += ran;
#ifndef NDEBUG
        stats.recorder_busy_us += MicrosecondsSince(start);
#endif
        done_cv.notify_all();
    }
}

} // namespace AmdGpu
