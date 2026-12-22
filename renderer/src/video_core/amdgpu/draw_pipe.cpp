// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <utility>

#include <immintrin.h>
#include <string>
#include <fmt/format.h>
#include "common/logging/log.h"
#include "common/nvtx.h"
#include "common/perf_monitor.h"
#include "common/scope_exit.h"
#include "common/thread.h"
#include "common/native_thread_priority.h"
#include "video_core/buffer_cache/direct_memory.h"
#include "video_core/amdgpu/draw_pipe.h"
#include "video_core/amdgpu/lock_time.h"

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
    if (split) {
        // FEAT-SGT-079: the second thread leaves its loop before the pipe goes; a thread still
        // waiting for the other owner's turn goes on (nothing is queued after the drain).
        // free52: each other owner's thread, by index.
        {
            std::scoped_lock lk{mutex};
            second_stop = true;
            for (u32 o = 1; o < owner_count; ++o) lanes[o].cv.notify_all();
        }
        for (u32 o = 1; o < owner_count; ++o) {
            lanes[o].left.fetch_add(u64{1} << 40);
            lanes[o].left.notify_all();
            lanes[o].ended.fetch_add(u64{1} << 40);
            lanes[o].ended.notify_all();
        }
        for (u32 o = 1; o < owner_count; ++o) {
            while (lanes[o].running.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
        }
    }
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

void DrawPipe::Push(Work&& work, JobKind kind, Prepare&& prepare, Work&& order) {
    const u32 push_kind = std::exchange(push_work, u32{0}); // FEAT-SGT-079
    // FEAT-SGT-079 (free52): the owner of a second-kind job (1 with two owners).
    const u32 push_to = std::clamp<u32>(std::exchange(push_owner, u32{1}), 1, owner_count - 1);
    t_job_where = 5; // the thread that queues the jobs
    if (stage_enabled) {
        {
            std::scoped_lock lk{mutex};
            exclusive = false;
            ++pushed;
            pushed_jobs.store(pushed, std::memory_order_release);
            NoteJobInfo(pushed, push_kind, push_to);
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
    // FEAT-SGT-079 (SHADGT_RECORDER_B_QUEUE): what brings the first owner's registers up to date
    // with the second owner's jobs before it, made outside the lock.
    Work catch_up;
    if (split && push_kind != 2 && split_hooks.catch_up) {
        catch_up = split_hooks.catch_up();
    }
    std::unique_lock lk{mutex};
    exclusive = false;
    ++pushed;
    pushed_jobs.store(pushed, std::memory_order_release);
    NoteJobInfo(pushed, push_kind, push_to);
    ++stats.pushed;
    const u32 to_owner = split && push_kind == 2 ? push_to : 0; // free52: by index
    if (Native::LockTime::t_gc_thread) [[unlikely]] { // FEAT-SGT-079 (free41): the GC thread's line
        Native::LockTime::GcNotePush(to_owner, gc_idle[to_owner].load(std::memory_order_relaxed));
    }
    if (to_owner != 0) {
        // Another owner's job, into its own queue. The first owner's leave item goes first
        // when this job starts a run (after the wait for space: the run may have ended meanwhile).
        Lane& lane = lanes[to_owner];
        if (lane.queue.size() >= max_pending) {
            ++stats.push_waits;
            const auto from = std::chrono::steady_clock::now(); // FEAT-SGT-079 (free4)
            Native::LockTime::WhereScope where{Native::LockTime::AtPushWait, to_owner}; // FEAT-SGT-079 (free19)
            Native::LockTime::GcWaitScope gc_wait{Native::LockTime::GcPush + to_owner}; // FEAT-SGT-079 (free41)
            done_cv.wait(lk, [&] { return lane.queue.size() < max_pending; });
            push_wait_ns.fetch_add(u64(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - from).count()), std::memory_order_relaxed);
        }
        // free52 (three owners and more): another non-first owner's open run ends before this job.
        for (u32 o = 1; o < owner_count; ++o) {
            if (o != to_owner) EndRunLocked(o, pushed, false);
        }
        if (!lane.open) {
            lane.open = true;
            queue.push_back(Work{});
            queue_numbers.push_back(pushed | LeaveItem | (u64(to_owner - 1) << LeaveOwnerShift));
            has_work.store(true, std::memory_order_release);
            if (recorder_waiting) {
                work_cv.notify_one();
            }
        }
        lane.queue.push_back(std::move(work));
        lane.numbers.push_back(pushed);
        lane.has_work.store(true, std::memory_order_release);
        if (lane.waiting) {
            lane.cv.notify_one();
        }
        return;
    }
    if (queue.size() >= max_pending) {
        ++stats.push_waits;
        const auto from = std::chrono::steady_clock::now(); // FEAT-SGT-079 (free4)
        Native::LockTime::WhereScope where{Native::LockTime::AtPushWait, 0}; // FEAT-SGT-079 (free19)
        Native::LockTime::GcWaitScope gc_wait{Native::LockTime::GcPush + 0}; // FEAT-SGT-079 (free41)
        done_cv.wait(lk, [this] { return queue.size() < max_pending; });
        push_wait_ns.fetch_add(u64(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - from).count()), std::memory_order_relaxed);
    }
    if (split) {
        // FEAT-SGT-079: another owner's open run ends before this job, on its own thread, under this job's
        // number (the job it leaves for). free52: each such owner, by index.
        for (u32 o = 1; o < owner_count; ++o) EndRunLocked(o, pushed, false);
        if (catch_up) {
            split_counts.catch_ups.fetch_add(1, std::memory_order_relaxed);
            queue.push_back(std::move(catch_up));
            queue_numbers.push_back(RegsItem);
        }
        queue_numbers.push_back(pushed);
    }
    queue.push_back(std::move(work));
    has_work.store(true, std::memory_order_release); // PERF-GTS-382
    stats.max_queued = std::max(stats.max_queued, queue.size());
    if (recorder_waiting) {
        work_cv.notify_one();
    }
}

void DrawPipe::EndRunLocked(u32 owner, u64 number, bool self) {
    // FEAT-SGT-079 (free52): what Push and the second thread did for the second owner, for owner `owner`.
    Lane& lane = lanes[owner];
    if (!lane.open) return;
    lane.open = false;
    ++lane.ends_queued;
    (self ? split_counts.self_ends : split_counts.gc_ends).fetch_add(1, std::memory_order_relaxed);
    lane.queue.push_back(Work{});
    lane.numbers.push_back(number | EndItem);
    if (self) return; // on its own thread, which takes it next
    lane.has_work.store(true, std::memory_order_release);
    if (lane.waiting) {
        lane.cv.notify_one();
    }
}

DrawPipe::AheadCounts DrawPipe::ahead_counts; // FEAT-SGT-079

void DrawPipe::NoteAhead(u64 number, u32 work, u32 job_owner, bool run_start) noexcept {
    // FEAT-SGT-079 (SHADGT_RECORDER_B_AHEAD, counted in turn): a job's anchor is the last job before
    // it that is not a draw inside a pass after its first (dispatches, every other job, a pass's
    // first draw). Only the other owners' jobs after the anchor could be left behind by a recorder
    // that starts this one early; the anchor itself it would wait for.
    const bool pass_first = std::exchange(push_pass_first, false);
    const u32 owner = job_owner; // the deal's owners (free52: by index)
    auto& c = ahead_counts;
    const auto add = [](std::atomic<u64>& v, u64 n = 1) { v.fetch_add(n, std::memory_order_relaxed); };
    add(c.jobs);
    const bool serial = (work != 1 && work != 2) || pass_first;
    u64 available = 0;
    if (serial) {
        add(pass_first ? c.pass_first : work == 3 ? c.dispatches : c.other_serial);
        ++push_owner_jobs[owner];
        push_at_anchor = push_owner_jobs;
        push_anchor_kind = pass_first ? 1 : work == 3 ? 2 : 3;
    } else {
        add(c.after_anchor);
        for (u32 other = 0; other < owner_count; ++other) { // free52: the owners that run
            if (other != owner) {
                available += push_owner_jobs[other] - push_at_anchor[other];
            }
        }
        ++push_owner_jobs[owner];
    }
    job_ahead[number & (JobInfoSize - 1)].store(available | (available ? push_anchor_kind << 32 : 0),
                                                std::memory_order_relaxed);
    if (available == 0) {
        return;
    }
    add(c.could_jobs);
    if (run_start) {
        add(c.could_runs);
        add(c.available, available);
        if (available > c.available_max.load(std::memory_order_relaxed)) {
            c.available_max.store(available, std::memory_order_relaxed); // the command thread only
        }
        add(c.available_hist[available < 16 ? 0 : available < 48 ? 1 : 2]);
        add(c.anchor_kind[std::clamp<u64>(push_anchor_kind, 1, 3) - 1]);
    }
}

DrawPipe::AheadBooks DrawPipe::TakeAheadBooks() {
    auto& c = ahead_counts;
    const auto take = [](std::atomic<u64>& v) { return v.exchange(0, std::memory_order_relaxed); };
    AheadBooks b;
    b.jobs = take(c.jobs);
    b.pass_first = take(c.pass_first);
    b.dispatches = take(c.dispatches);
    b.other_serial = take(c.other_serial);
    b.after_anchor = take(c.after_anchor);
    b.could_jobs = take(c.could_jobs);
    b.could_runs = take(c.could_runs);
    b.available = take(c.available);
    b.available_max = take(c.available_max);
    b.remaining_runs = take(c.remaining_runs);
    b.remaining = take(c.remaining);
    b.remaining_max = take(c.remaining_max);
    b.remaining_none = take(c.remaining_none);
    for (u32 i = 0; i < 3; ++i) {
        b.available_hist[i] = take(c.available_hist[i]);
        b.anchor_kind[i] = take(c.anchor_kind[i]);
        b.remaining_hist[i] = take(c.remaining_hist[i]);
    }
    return b;
}

bool DrawPipe::AheadBooksOn() {
    static const bool on = [] {
        const char* locks = std::getenv("SHADGT_RECORDER_B_LOCKS");
        const char* queue = std::getenv("SHADGT_RECORDER_B_QUEUE");
        return locks && locks[0] == '1' && queue && queue[0] == '1';
    }();
    return on;
}

void DrawPipe::NoteAheadStart(u32 me, u64 number) noexcept {
    // FEAT-SGT-079 (counted in turn): read before the turn wait; inside the job it is always 0.
    static thread_local u64 last_run = ~u64{0};
    const u64 ahead = JobAheadOf(number) & 0xffffffff;
    if (ahead == 0 || !AheadBooksOn()) {
        return;
    }
    const u64 run = JobInfoOf(number) >> 8;
    if (run == last_run) {
        return; // only the run's first such job
    }
    last_run = run;
    t_ahead_run = run; // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP): the same sample, kept for the run
    for (u32 o = 0; o < owner_count; ++o) { // free52: the owners that run
        t_ahead_done[o] = OwnerJobsDone(o);
    }
    u64 remaining = 0;
    for (u32 o = 0; o < owner_count; ++o) {
        if (o != me) {
            const u64 before = OwnerJobsBefore(o, number);
            remaining += before - std::min(before, OwnerJobsDone(o));
        }
    }
    remaining = std::min(remaining, ahead); // those before the anchor it would wait for
    auto& c = ahead_counts;
    const auto add = [](std::atomic<u64>& v, u64 n = 1) { v.fetch_add(n, std::memory_order_relaxed); };
    add(c.remaining_runs);
    if (remaining == 0) {
        add(c.remaining_none);
        return;
    }
    add(c.remaining, remaining);
    u64 most = c.remaining_max.load(std::memory_order_relaxed);
    while (remaining > most &&
           !c.remaining_max.compare_exchange_weak(most, remaining, std::memory_order_relaxed)) {
    }
    add(c.remaining_hist[remaining < 16 ? 0 : remaining < 48 ? 1 : 2]);
}

void DrawPipe::EnableSecondQueue(SecondQueueHooks hooks, u32 owners) {
    std::scoped_lock lk{mutex};
    split_hooks = std::move(hooks);
    split = true;
    first_pipe.store(this, std::memory_order_release); // FEAT-SGT-079 (free4)
    // FEAT-SGT-079 (free52): more than two owners only with the job books (each owner's count before a job).
    // The books first, then the count (a release store): a thread that reads the count reads them.
    const u32 count = owners > 2 && job_before ? std::min(owners, MaxOwners) : 2;
    for (u32 o = 2; o < count; ++o) {
        job_before_owner[o] = std::make_unique<std::atomic<u64>[]>(JobInfoSize);
    }
    if (count > 2) job_owner_ix = std::make_unique<std::atomic<u8>[]>(JobInfoSize);
    for (u32 o = 1; o < count; ++o) {
        lanes[o].running.store(true, std::memory_order_release);
    }
    owner_count.store(count, std::memory_order_release);
}

DrawPipe::SplitStats DrawPipe::TakeSplitStats() {
    SplitStats s;
    const auto take = [](std::atomic<u64>& v) { return v.exchange(0, std::memory_order_relaxed); };
    auto& c = split_counts;
    for (u32 i = 0; i < MaxOwners; ++i) { // free53: every owner
        s.taken[i] = take(c.taken[i]);
        s.waits[i] = take(c.waits[i]);
        s.wait_us[i] = take(c.wait_us[i]);
        s.wait_max_us[i] = take(c.wait_max_us[i]);
        s.mark_short[i] = take(c.mark_short[i]);
    }
    s.leaves = take(c.leaves);
    s.gc_ends = take(c.gc_ends);
    s.self_ends = take(c.self_ends);
    s.catch_ups = take(c.catch_ups);
    s.idle_deferred = take(c.idle_deferred);
    s.urgent_deferred = take(c.urgent_deferred);
    return s;
}

void DrawPipe::WaitTurn(u32 me, u64 number) {
    Native::LockTime::WaitScope turn_time{Native::LockTime::Turn}; // FEAT-SGT-079 (LOCKTIME)
    // FEAT-SGT-079 (free44): the turn's time by the kind of job waited for (timed only).
    struct KindTime {
        u32 me;
        u64 number;
        u64 from = Native::LockTime::Timed() ? Native::LockTime::Ticks() : 0;
        ~KindTime() {
            if (!from || me >= Native::LockTime::g_turn_kind.size()) return; // free50: N slots
            const u64 kind = std::min<u64>(JobInfoOf(number) & 0xff, Native::LockTime::kTurnKinds - 1);
            auto& t = Native::LockTime::g_turn_kind[me];
            t.ticks[kind].fetch_add(Native::LockTime::Ticks() - from, std::memory_order_relaxed);
            t.waits[kind].fetch_add(1, std::memory_order_relaxed);
        }
    } kind_time{me, number};
    // FEAT-SGT-079 (SHADGT_RECORDER_B_QUEUE): in turn. The other owner has ended every run before
    // this item (its end or leave item was queued before this one), then its mark covers its
    // jobs before this one. Outside every lock: a short spin, then a wait on the counter.
    // free52: the first owner waits for every other owner's runs before this item; any other owner for the
    // first owner's leave item that starts its own run (never for a third owner: no order rule among them).
    const auto turn = [&] {
        if (me == 0) return FirstHoldsTurn();
        return lanes[me].left.load(std::memory_order_acquire) > lanes[me].ended_local;
    };
    if (!turn()) {
        const auto start = std::chrono::steady_clock::now();
        for (u32 spins = 0; spins < 4096 && !turn(); ++spins) {
            _mm_pause();
        }
        // FEAT-SGT-079 (free16): about to block for the turn: a list the sequencer asked for goes first
        // (its owner's mark then moves; nothing else here waits on it).
        if (!turn()) OfferPublish(me);
        // FEAT-SGT-079 (free4): a job at level 2 or 3 whose turn is not given in 2 s goes on (counted).
        // Not a fall-back: level 1 waits for more turns, not fewer. Level 1 waits as before.
        // free10: with FREE_TURN too: this polling wait serves the second owner's ask for a run.
        const bool timed = Native::LockTime::FreeLevelOf(number) >= 2;
        while (!turn()) {
            if (me == 1 && split_hooks.poll && split_hooks.poll(false)) {
                std::this_thread::yield(); // the late-publish test's held list is due soon
                continue;
            }
            if (timed) {
                if (std::chrono::steady_clock::now() - start >= std::chrono::seconds{2}) {
                    turn_timeouts.fetch_add(1, std::memory_order_relaxed);
                    break;
                }
                // A run the second owner asked for does not wait out this owner's turn.
                if (me == 0 && first_call_wanted.load(std::memory_order_relaxed)) RunFirstCall();
                OfferPublish(me); // FEAT-SGT-079 (free16): an ask made while it polls for the turn
                std::this_thread::yield();
                continue;
            }
            // free52: the first owner waits on the first owner whose runs before it have not ended.
            u32 lane_of = me;
            if (me == 0) {
                lane_of = 1;
                for (u32 o = 1; o < owner_count; ++o) {
                    if (lanes[o].ended.load(std::memory_order_acquire) < lanes[o].left_local) {
                        lane_of = o;
                        break;
                    }
                }
            }
            auto& counter = me == 0 ? lanes[lane_of].ended : lanes[lane_of].left;
            const u64 seen = counter.load(std::memory_order_acquire);
            if (turn()) {
                break;
            }
            counter.wait(seen, std::memory_order_acquire);
        }
        const u64 us = MicrosecondsSince(start);
        auto& c = split_counts;
        c.waits[me].fetch_add(1, std::memory_order_relaxed);
        c.wait_us[me].fetch_add(us, std::memory_order_relaxed);
        if (us > c.wait_max_us[me].load(std::memory_order_relaxed)) {
            c.wait_max_us[me].store(us, std::memory_order_relaxed); // written by this thread only
        }
    }
    // The mark: the other owner's lists before this item are published. It stands still once the
    // other owner has ended its run, so a short one is counted, not waited for (a refused
    // hand-over leaves a list open, as it does today).
    // free52: each other owner, by index (two owners: the other one, as before).
    bool short_mark = false;
    for (u32 other = 0; other < owner_count; ++other) {
        if (other == me) continue;
        const u64 need = OwnerJobsBefore(other, number);
        if (OwnerMark(other) < need) {
            for (u32 spins = 0; spins < 1024 && OwnerMark(other) < need; ++spins) {
                _mm_pause();
            }
            short_mark = short_mark || OwnerMark(other) < need;
        }
    }
    if (short_mark) {
        split_counts.mark_short[me].fetch_add(1, std::memory_order_relaxed);
    }
}

void DrawPipe::AskPublish(u32 owner) noexcept {
    // FEAT-SGT-079 (free16): the flag first, then the wake under the pipe's lock (a leaf here), once
    // per ask: an owner asked already is not woken again.
    if (owner >= publish_asked.size() || publish_asked[owner].exchange(true, std::memory_order_acq_rel)) return;
    DrawPipe* pipe = first_pipe.load(std::memory_order_acquire);
    if (!pipe) return;
    std::scoped_lock lk{pipe->mutex};
    if (pipe->recorder_waiting) pipe->work_cv.notify_all();
    for (u32 o = 1; o < owner_count; ++o) { // free52: each other owner's thread
        if (pipe->lanes[o].waiting) pipe->lanes[o].cv.notify_all();
    }
}

void DrawPipe::AskFirstOwner() noexcept {
    // FEAT-SGT-079 (free4): the flag first, then the wake under the pipe's lock (a leaf here).
    DrawPipe* pipe = first_pipe.load(std::memory_order_acquire);
    if (!pipe) return;
    pipe->first_call_wanted.store(true, std::memory_order_release);
    std::scoped_lock lk{pipe->mutex};
    if (pipe->recorder_waiting) pipe->work_cv.notify_all();
}

void DrawPipe::RunFirstCall() {
    if (first_call_wanted.exchange(false, std::memory_order_acq_rel) && split_hooks.first_call) {
        split_hooks.first_call();
    }
}

void DrawPipe::RunOwner(u32 me) {
    // FEAT-SGT-079 (free52): what was RunSecond, for owner `me` (1 on) and its own lane.
    Lane& lane = lanes[me];
    t_job_where = 4;
    if (Native::LockTime::On()) Native::LockTime::Register(Native::LockTime::KindRecorder, me); // FEAT-SGT-079
    static const u64 spin_us = [] {
        const char* env = std::getenv("SHADGT_RECORDER_SPIN_US");
        return env && *env ? std::strtoull(env, nullptr, 10) : u64{100};
    }();
    // The late-publish test is the second owner's alone.
    const bool polls = me == 1 && bool(split_hooks.poll);
    std::deque<Work> batch;
    std::deque<u64> numbers;
    for (;;) {
        {
            std::unique_lock lk{mutex};
            bool spun = false;
            while (lane.queue.empty() && !second_stop) {
                if (lane.open) {
                    // Run dry with a run open: nothing was queued after its last job, so it ends
                    // here, as the recorder's idle hook ended it before (the next job of this
                    // owner starts a new run behind a leave item of the first).
                    EndRunLocked(me, 0, true);
                    break;
                }
                if (polls && split_hooks.poll(false)) {
                    lk.unlock();
                    std::this_thread::yield();
                    lk.lock();
                    continue;
                }
                if (Native::LockTime::Timed()) gc_idle[me].store(true, std::memory_order_relaxed); // FEAT-SGT-079 (free41)
                if (!spun && spin_us != 0) {
                    Native::LockTime::WaitScope idle_time{Native::LockTime::QueueWait}; // FEAT-SGT-079
                    spun = true;
                    lk.unlock();
                    const auto until =
                        std::chrono::steady_clock::now() + std::chrono::microseconds{spin_us};
                    u32 turns = 0;
                    while (!lane.has_work.load(std::memory_order_acquire)) {
                        _mm_pause();
                        if ((++turns & 63) == 0 && std::chrono::steady_clock::now() >= until) break;
                    }
                    lk.lock();
                    continue;
                }
                Native::LockTime::WaitScope idle_time{Native::LockTime::QueueWait}; // FEAT-SGT-079
                lane.waiting = true;
                // FEAT-SGT-079 (free16): an ask to publish wakes it (published below, outside the lock).
                lane.cv.wait(lk, [&] { return !lane.queue.empty() || second_stop || PublishAsked(me); });
                if (lane.queue.empty() && !second_stop && PublishAsked(me)) {
                    lk.unlock();
                    OfferPublish(me);
                    lk.lock();
                    continue;
                }
                lane.waiting = false;
            }
            if (lane.queue.empty()) {
                break; // stopped
            }
            if (lane.queue.size() >= max_pending) {
                done_cv.notify_all(); // the command thread may wait for space
            }
            if (Native::LockTime::Timed()) gc_idle[me].store(false, std::memory_order_relaxed); // FEAT-SGT-079 (free41)
            batch.swap(lane.queue);
            numbers.swap(lane.numbers);
            lane.has_work.store(false, std::memory_order_release);
        }
        u64 ran = 0;
        while (!batch.empty()) {
            Work work = std::move(batch.front());
            batch.pop_front();
            u64 number = numbers.front();
            numbers.pop_front();
            if (polls) {
                split_hooks.poll(true); // a held list goes before the next work
            }
            if (number & EndItem) {
                number &= NumberMask;
                t_job_number = number;
                t_job_info = number ? JobInfoOf(number) : 0;
                t_job_item = true;
                split_hooks.leave(me);
                Native::LockTime::NoteRun(); // FEAT-SGT-079 (LOCKTIME)
                t_job_item = false;
                t_job_number = 0;
                t_job_info = 0;
                ++lane.ended_local;
                lane.ended.fetch_add(1, std::memory_order_release);
                lane.ended.notify_all();
                std::scoped_lock lk{mutex};
                if (recorder_waiting) {
                    work_cv.notify_all(); // the idle hook or urgent work waited for the turn
                }
                done_cv.notify_all(); // a drain waits for the end
                continue;
            }
            NoteAheadStart(me, number); // FEAT-SGT-079 (counted only)
            // FEAT-SGT-079 (free4): a draw at level 2 or 3 does not wait for the turn.
            // free10: and with FREE_TURN it does.
            if (!Native::LockTime::FreeSkipsTurn(number) || !IsDrawJob(number)) WaitTurn(me, number);
            if (Native::LockTime::Timed()) split_counts.taken[me].fetch_add(1, std::memory_order_relaxed); // FEAT-SGT-079 (free32): the 10 s line's count
            t_job_number = number;
            t_job_info = JobInfoOf(number);
            t_job_owner = me; // FEAT-SGT-079 (free17): this thread's jobs are its owner's
            NoteJobTaken(number); // FEAT-SGT-079 (free4): the highest, with two threads
            {
                FlightScope flight_scope{me}; // FEAT-SGT-079 (free9)
                Native::LockTime::JobScope job_time; // FEAT-SGT-079 (LOCKTIME)
                Native::LockTime::MarkFreeCandidate(JobWork() == 1 || JobWork() == 2); // FEAT-SGT-079 (free1): a draw
                work();
                if (const auto end = job_end_hook.load(std::memory_order_relaxed)) [[unlikely]] end(); // FEAT-SGT-079 (free3)
            }
            NoteOwnerJobDone(me);
            t_job_number = 0;
            t_job_info = 0;
            OfferPublish(me); // FEAT-SGT-079 (free16): asked by the sequencer: its list now
            ++ran;
            finished_jobs.fetch_add(1);
        }
        std::scoped_lock lk{mutex};
        finished += ran;
        done_cv.notify_all();
    }
    lane.running.store(false, std::memory_order_release);
}

void DrawPipe::Forward(Work&& work) {
    std::unique_lock lk{mutex};
    if (queue.size() >= max_pending) {
        ++stats.push_waits;
        Native::LockTime::WhereScope where{Native::LockTime::AtPushWait, 2}; // FEAT-SGT-079 (free19)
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
    Native::LockTime::WhereScope where{Native::LockTime::AtStageWait, 1}; // FEAT-SGT-079 (free19)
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
            Native::LockTime::WhereScope where{Native::LockTime::AtStageWait, 2}; // FEAT-SGT-079 (free19)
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
                    Native::LockTime::WhereScope where{Native::LockTime::AtStageWait, 3}; // FEAT-SGT-079 (free19)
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
    return finished == pushed && !recorder_callback_running && SecondEnded();
}

void DrawPipe::Drain() {
    if (OnRecorderThread()) {
        return;
    }
    std::unique_lock lk{mutex};
    ++stats.drains;
    // FEAT-SGT-079 (SHADGT_RECORDER_B_QUEUE): and the second owner's run is ended (its list
    // published, the turn handed back); it ends itself once it runs dry.
    if (finished == pushed && !recorder_callback_running && SecondEnded()) {
        exclusive = true;
        return;
    }
    ++stats.drains_that_waited;
#ifndef NDEBUG
    const auto start = std::chrono::steady_clock::now(); // PERF-SGT-025: the report's only
#endif
    const u64 target = pushed;
    Native::LockTime::WhereScope where{Native::LockTime::AtStageWait, 4}; // FEAT-SGT-079 (free19): a drain
    done_cv.wait(lk, [this, target] {
        return finished >= target && !recorder_callback_running && SecondEnded();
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

DrawPipe::DownstreamCounts DrawPipe::TakeDownstreamCounts() noexcept {
    const auto take = [](std::atomic<u64>& v) { return v.exchange(0, std::memory_order_relaxed); };
    auto& c = ds_counts;
    return {take(c.urgent_runs), take(c.idle_runs), take(c.ahead_of_turn), take(c.gave_up),
            take(c.windows), take(c.windows_differ)};
}

u64 DrawPipe::FirstPlaceLocked() const {
    if (t_job_number != 0) {
        return t_job_number;
    }
    const auto next = [](const std::deque<u64>& numbers) -> u64 {
        for (const u64 n : numbers) {
            if (!(n & RegsItem)) return n & NumberMask;
        }
        return 0;
    };
    if (a_batch_numbers) {
        if (const u64 n = next(*a_batch_numbers)) return n;
    }
    if (const u64 n = next(queue_numbers)) return n;
    return 0; // nothing queued for it: its place is after every job queued so far
}

bool DrawPipe::FirstMayRunLocked(bool count) {
    if (!downstream) {
        return FirstHoldsTurn();
    }
    // FEAT-SGT-079: in front when every other owner's mark covers its jobs before this place.
    const u64 place = FirstPlaceLocked();
    bool front = true;
    for (u32 o = 1; o < OwnerCount(); ++o) {
        const u64 need = place != 0 ? OwnerJobsBefore(o, place) : OwnerJobsPushed(o);
        front = front && OwnerMark(o) >= need;
    }
    const bool turn = FirstHoldsTurn();
    if (count && front != turn) {
        (front ? ds_counts.ahead_of_turn : ds_counts.gave_up).fetch_add(1, std::memory_order_relaxed);
    }
    return front || turn;
}

void DrawPipe::RunUrgent() {
    if (!has_urgent.load(std::memory_order_acquire)) {
        return;
    }
    if (downstream) { // FEAT-SGT-079: by its place in job order
        std::scoped_lock lk{mutex};
        if (!FirstMayRunLocked(true)) {
            split_counts.urgent_deferred.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    } else if (!FirstHoldsTurn()) {
        // FEAT-SGT-079 (SHADGT_RECORDER_B_QUEUE): not while the second owner's run is open; the
        // second thread wakes the recorder when it ends it.
        split_counts.urgent_deferred.fetch_add(1, std::memory_order_relaxed);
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
        if (downstream) ds_counts.urgent_runs.fetch_add(1, std::memory_order_relaxed);
    }
    // FEAT-SGT-079: urgent work has no place in the game-command thread's order.
    const u64 job_number = std::exchange(t_job_number, u64{0});
    const u64 job_info_kept = std::exchange(t_job_info, u64{0});
    const u32 job_where = std::exchange(t_job_where, u32{2});
    Native::LockTime::WhereScope where_job{Native::LockTime::AtJob, u32(job_number & 0xffffff)}; // FEAT-SGT-079 (free19)
    if (before_work_on.load(std::memory_order_acquire)) before_work();
    for (auto& job : jobs) {
        job();
    }
    t_job_number = job_number;
    t_job_info = job_info_kept;
    t_job_where = job_where;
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

void DrawPipe::Run(std::stop_token stop) {
    SCOPE_EXIT { Common::UpdateCoreOwner(1, false); };
#ifdef RYTY_GPU
    Common::NativeThreadPriority native_priority;
#endif
    if (thread_init) {
        thread_init();
    }
    Common::PreferPerformanceCores(); // PERF-088
    Common::ClaimRendererCore(Common::RendererCore::Recorder); // PERF-SGT-301
    recorder_id.store(std::this_thread::get_id(), std::memory_order_release);
    t_job_where = 4; // FEAT-SGT-079
    if (Native::LockTime::On()) Native::LockTime::Register(Native::LockTime::KindRecorder, 0); // FEAT-SGT-079
    // PERF-088: on which kind of core the recorder ran its jobs, every 10 s.
    std::array<u64, 2> core_jobs{};
    auto core_since = std::chrono::steady_clock::now();

    std::deque<Work> batch;
    std::deque<u64> batch_numbers; // FEAT-SGT-079
    a_batch_numbers = &batch_numbers; // FEAT-SGT-079: read by the place test, on this thread
    while (true) {
#ifdef RYTY_GPU
        native_priority.Update(Vulkan::NativeModeRequested() && Common::NativeCpuPriorityRequested());
#endif
        if (first_call_wanted.load(std::memory_order_acquire)) [[unlikely]] { // FEAT-SGT-079 (free4)
            // Not while a caller holds the drained pipe (it writes the main ring too), and a drain waits for it.
            std::unique_lock lk{mutex};
            if (!exclusive) {
                recorder_callback_running = true;
                lk.unlock();
                RunFirstCall();
                lk.lock();
                recorder_callback_running = false;
                done_cv.notify_all();
            }
        }
        {
            RecorderParts::Running running; // DIAG-GT7-005
            RunUrgent();
        }
        {
            std::unique_lock lk{mutex};
            if (idle_hook && queue.empty() && !FirstMayRunLocked(true)) {
                // FEAT-SGT-079 (SHADGT_RECORDER_B_QUEUE): the second owner's run is open; the
                // hook runs once it has ended it (it wakes this thread).
                if (!idle_owed) {
                    split_counts.idle_deferred.fetch_add(1, std::memory_order_relaxed);
                }
                idle_owed = true;
            } else if (idle_hook && queue.empty()) {
                idle_owed = false;
                // The hook can submit to the same scheduler as a caller that drained the pipe.
                // If the caller got the caches first, it may release them without pushing a job.
                if (exclusive) {
                    // FEAT-SGT-079 (free19): the hang report: another caller holds the caches.
                    Native::LockTime::WhereScope where_exclusive{Native::LockTime::AtQueueWait, 9};
                    recorder_waiting = true;
                    work_cv.wait(lk, [&] { return !exclusive || stop.stop_requested(); });
                    recorder_waiting = false;
                }
                if (queue.empty() && !stop.stop_requested()) {
                    recorder_callback_running = true;
                    if (downstream) ds_counts.idle_runs.fetch_add(1, std::memory_order_relaxed);
                    lk.unlock();
                    {
                        RecorderParts::Running running; // DIAG-GT7-005
                        t_job_where = 1; // FEAT-SGT-079
                        if (before_work_on.load(std::memory_order_acquire)) before_work();
                        idle_hook(); // D5, PERF-GT7-008
                        t_job_where = 4;
                    }
                    lk.lock();
                    recorder_callback_running = false;
                    done_cv.notify_all();
                }
            }
            // FEAT-SGT-079 (free16): asked to publish while it has no work: as the idle hook runs (not while
            // a caller holds the caches, flagged so a drain waits for it).
            if (queue.empty() && !exclusive && PublishAsked(0) && !stop.stop_requested()) {
                recorder_callback_running = true;
                lk.unlock();
                OfferPublish(0);
                lk.lock();
                recorder_callback_running = false;
                done_cv.notify_all();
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
            if (queue.empty() && Native::LockTime::Timed()) gc_idle[0].store(true, std::memory_order_relaxed); // FEAT-SGT-079 (free41)
            if (queue.empty() && spin_us != 0 && !stop.stop_requested()) {
                Native::LockTime::WaitScope idle_time{Native::LockTime::QueueWait}; // FEAT-SGT-079
                lk.unlock();
                const auto until =
                    std::chrono::steady_clock::now() + std::chrono::microseconds{spin_us};
                u32 turns = 0;
                while (!has_work.load(std::memory_order_acquire) &&
                       !has_urgent.load(std::memory_order_acquire)) {
                    _mm_pause();
                    if ((++turns & 63) == 0 && std::chrono::steady_clock::now() >= until) break;
                }
                lk.lock();
            }
            if (queue.empty()) {
                Native::LockTime::WaitScope idle_time{Native::LockTime::QueueWait}; // FEAT-SGT-079
                recorder_waiting = true;
#ifndef NDEBUG
                const auto idle_from = std::chrono::steady_clock::now(); // DIAG-114
#endif
                work_cv.wait(lk, [&] {
                    // FEAT-SGT-079: urgent work and an owed idle hook wait for the turn.
                    return !queue.empty() ||
                           (!urgent.empty() && !exclusive && FirstMayRunLocked(false)) ||
                           (idle_owed && FirstMayRunLocked(false)) || stop.stop_requested() ||
                           (first_call_wanted.load(std::memory_order_acquire) && !exclusive) || // FEAT-SGT-079 (free4)
                           (PublishAsked(0) && !exclusive); // FEAT-SGT-079 (free16)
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
                if ((!urgent.empty() || idle_owed ||
                     (first_call_wanted.load(std::memory_order_acquire) && !exclusive) ||
                     (PublishAsked(0) && !exclusive)) && // FEAT-SGT-079 (free16): published below
                    !stop.stop_requested()) {
                    continue; // urgent work only (or the idle hook owed, FEAT-SGT-079)
                }
                return; // Stopped with nothing left to do.
            }
            // Take what is queued now; new work keeps queueing behind it meanwhile.
            if (Native::LockTime::Timed()) gc_idle[0].store(false, std::memory_order_relaxed); // FEAT-SGT-079 (free41)
            batch.swap(queue);
            batch_numbers.swap(queue_numbers); // FEAT-SGT-079 (empty unless the second queue is on)
            has_work.store(false, std::memory_order_release); // PERF-GTS-382 (under the lock)
            if (batch.size() >= max_pending) {
                done_cv.notify_all(); // A producer may wait for space.
            }
        }
        Common::UpdateCoreOwner(1, true); // PERF-GT7-048
#ifndef NDEBUG
        const auto start = std::chrono::steady_clock::now(); // PERF-SGT-025: the report's only
#endif
        u64 ran = 0;
        Common::Nvtx::Scope nvtx{"recording"}; // DIAG-056
        RecorderParts::Running running;        // DIAG-GT7-005
        while (!batch.empty()) {
            Work work = std::move(batch.front());
            batch.pop_front();
            u64 number = 0; // FEAT-SGT-079 (SHADGT_RECORDER_B_QUEUE): the number it was queued with
            if (split) {
                number = batch_numbers.front();
                batch_numbers.pop_front();
                if (number & RegsItem) {
                    work(); // the second owner's register changes, into this thread's copy
                    continue;
                }
                if (number & LeaveItem) {
                    // This owner ends its run (publishes its list, hands the turn over) before
                    // another owner's run, under that run's first job's number, as before.
                    // free52: the item names that owner (1 on).
                    const u32 to = 1 + u32((number >> LeaveOwnerShift) & 7);
                    Lane& to_lane = lanes[std::min(to, MaxOwners - 1)];
                    number &= NumberMask;
                    // FEAT-SGT-079 (free4): at level 2 or 3 the hand-over does not wait for the turn;
                    // the sequencer orders the lists by job number.
                    if (!Native::LockTime::FreeSkipsTurn(number)) WaitTurn(0, number); // free10: FREE_TURN waits
                    t_job_number = number;
                    t_job_info = JobInfoOf(number);
                    t_job_item = true;
                    split_hooks.leave(0);
                    Native::LockTime::NoteRun(); // FEAT-SGT-079 (LOCKTIME)
                    t_job_item = false;
                    t_job_number = 0;
                    t_job_info = 0;
                    ++to_lane.left_local;
                    to_lane.left.fetch_add(1, std::memory_order_release);
                    to_lane.left.notify_all();
                    split_counts.leaves.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
            }
            // PERF-GT7-124 (SHADGT_JOB_PREFETCH=0 off): the next job's captures were written by the
            // command thread on another core: the register delta, the extents and the selected
            // pipeline with each stage's user data, about 1 KB. Asked for now, they arrive
            // while this job is recorded; their first reads were ~8% of the recorder's busy
            // time in a 20-car race (the job itself, InstallDrawStages and the selection's move).
            static const bool prefetch_next = [] {
                const char* env = std::getenv("SHADGT_JOB_PREFETCH");
                return !(env && env[0] == '0');
            }();
            // PERF-GT7-126: the job after it gets its captures asked for too, so that by the
            // time it is next, its hints (the selection and the register delta, behind
            // pointers since PERF-GT7-125) can be read and asked for in turn.
            if (prefetch_next && !batch.empty()) {
                if (batch.size() > 1) {
                    batch[1].Prefetch(512);
                } else {
                    batch.front().Prefetch(512);
                }
                batch.front().PrefetchHints();
            }
            ++t_recorder_jobs; // FEAT-SGT-094
            if (first_call_wanted.load(std::memory_order_relaxed)) [[unlikely]] RunFirstCall(); // FEAT-SGT-079 (free4)
            if (split) { // FEAT-SGT-079: after the second owner's jobs before it
                NoteAheadStart(0, number); // FEAT-SGT-079 (counted only)
                // FEAT-SGT-079 (free4): a draw at level 2 or 3 does not wait for the turn; other jobs do.
                // free10: and with FREE_TURN it does.
                static const bool labels_wait = [] {
                    const char* env = std::getenv("SHADGT_RECORDER_B_LABEL_TURN");
                    return env && env[0] == '1';
                }();
                if (!Native::LockTime::FreeSkipsTurn(number)) {
                    WaitTurn(0, number);
                } else if (!labels_wait && IsLabelJob(number)) {
                    t_turn_due = number; // taken where it is needed (TakeTurn)
                } else if (!IsDrawJob(number)) {
                    WaitTurn(0, number);
                }
                if (Native::LockTime::Timed()) split_counts.taken[0].fetch_add(1, std::memory_order_relaxed); // FEAT-SGT-079 (free32): the 10 s line's count
                t_job_number = number;
            } else {
                t_job_number = ++jobs_run; // FEAT-SGT-079: its number in the queueing order
            }
            if (split) {
                NoteJobTaken(t_job_number); // FEAT-SGT-079 (free4): the highest, with two threads
            } else {
                jobs_taken.store(t_job_number, std::memory_order_relaxed);
            }
            t_job_info = JobInfoOf(t_job_number);
            t_job_owner = (t_job_info & 0xff) == 2 ? 1 : 0; // FEAT-SGT-079 (free17): a kept job is the second owner's
            if (before_work_on.load(std::memory_order_acquire)) before_work();
            {
                FlightScope flight_scope{0}; // FEAT-SGT-079 (free9)
                Native::LockTime::JobScope job_time; // FEAT-SGT-079 (LOCKTIME)
                Native::LockTime::MarkFreeCandidate(JobWork() == 1 || JobWork() == 2); // FEAT-SGT-079 (free1): a draw
                work();
                if (const auto end = job_end_hook.load(std::memory_order_relaxed)) [[unlikely]] end(); // FEAT-SGT-079 (free3)
            }
            t_turn_due = 0;
            if (job_info && (t_job_info & 0xff) != 2) NoteOwnerJobDone(0); // the first owner's
            t_job_number = 0;
            t_job_info = 0;
            OfferPublish(0); // FEAT-SGT-079 (free16): asked by the sequencer: its list now
            ++ran;
#ifndef NDEBUG
            // PERF-088 (PERF-SGT-025: a processor-number call per job, for a report only)
            if (const int fast = Common::CurrentCoreIsFast(); fast >= 0) {
                ++core_jobs[fast];
            }
#endif
            const u64 done = finished_jobs.fetch_add(1) + 1;
            if (const u64 target = stage_wait_target.load();
                target != 0 && done >= target) {
                std::scoped_lock lk{stage_wait_mutex};
                stage_wait_cv.notify_all();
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
        std::scoped_lock lk{mutex};
        finished += ran;
#ifndef NDEBUG
        stats.recorder_busy_us += MicrosecondsSince(start);
#endif
        done_cv.notify_all();
    }
}

} // namespace AmdGpu
