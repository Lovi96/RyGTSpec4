// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <functional>
#include <cstdlib>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <immintrin.h>
#include <boost/container/small_vector.hpp>

#include "common/assert.h"
#include "common/debug.h"
#include "common/diagnostics.h"
#include "common/logging/log.h"
#include "common/perf_monitor.h"
#include "common/scope_exit.h"
#include "common/thread.h"
#include "imgui/renderer/texture_manager.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "common/nvtx.h"
#include "video_core/amdgpu/draw_pipe.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/amdgpu/lock_time.h"
#include "video_core/renderer_vulkan/vk_lost_book.h"
#include "ryty_gpu/ryty_diag.h"
#include "parallel_submit_context.h"

namespace Vulkan {
namespace { thread_local u64 active_submit_signal=0; }
u64 ActiveSubmitSignal() noexcept {return active_submit_signal;}
ScopedSubmitSignal::ScopedSubmitSignal(u64 signal) noexcept : previous_(active_submit_signal) {active_submit_signal=signal;}
ScopedSubmitSignal::~ScopedSubmitSignal() {active_submit_signal=previous_;}

namespace { thread_local Scheduler::ListKey t_list_key{}; } // FEAT-SGT-079 (S3)
Scheduler::ListKey Scheduler::ThreadListKey() noexcept {
    return t_list_key;
}
Scheduler::ListKeyScope::ListKeyScope(u32 owner, u64 list) noexcept : saved{t_list_key} {
    t_list_key = {owner, list};
}
Scheduler::ListKeyScope::~ListKeyScope() {
    t_list_key = saved;
}

namespace { thread_local bool t_cpu_read_submit = false; } // FEAT-SGT-079 (S5)
Scheduler::CpuReadScope::CpuReadScope() noexcept : saved{t_cpu_read_submit} {
    t_cpu_read_submit = true;
}
Scheduler::CpuReadScope::~CpuReadScope() {
    t_cpu_read_submit = saved;
}

// FEAT-SGT-079 (S4): the command thread, and why a producer submits (MergeFollow::submits).
namespace {
thread_local bool t_command_thread = false;
thread_local u32 t_submit_cause = 0; // 0: from the submit info
u64 NowNs() noexcept {
    return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
                   .count());
}
} // namespace

std::mutex Scheduler::submit_mutex;

#ifndef NDEBUG
// PERF-DIAG-001: where threads block on the GPU (scheduler Wait/Finish), reported every 2 s.
static void RecordGpuWait(const std::source_location& loc, std::chrono::steady_clock::duration d) {
    auto& counters = Common::GetWorkCounters();
    ++counters.gpu_waits;
    counters.gpu_wait_us += u64(std::chrono::duration_cast<std::chrono::microseconds>(d).count());
    RyDiag::RecordElapsed(RyDiag::Zone::GpuWait, d, loc.line());
    if (!Common::DiagnosticsBuilt) {
        return; // the table below only feeds the 2 s report
    }
    static std::mutex mutex;
    static std::map<std::string, std::pair<u32, double>> sites;
    static auto window_start = std::chrono::steady_clock::now();
    std::scoped_lock lk{mutex};
    std::string_view file = loc.file_name();
    if (const auto slash = file.find_last_of("/\\"); slash != std::string_view::npos) {
        file.remove_prefix(slash + 1);
    }
    auto& site = sites[fmt::format("{}:{}", file, loc.line())];
    ++site.first;
    site.second += std::chrono::duration<double, std::milli>(d).count();
    const auto now = std::chrono::steady_clock::now();
    if (now - window_start < std::chrono::seconds{2}) {
        return;
    }
    std::string summary;
    for (const auto& [name, stat] : sites) {
        summary += fmt::format(" {}={}/{:.1f}ms", name, stat.first, stat.second);
    }
    LOG_WARNING(Render_Vulkan, "GPU waits in {:.1f} s (count/total):{}",
                std::chrono::duration<double>(now - window_start).count(), summary);
    sites.clear();
    window_start = now;
}

#endif
Scheduler::Scheduler(const Instance& instance)
    : instance{instance}, work_semaphore{instance}, command_pool{instance, &work_semaphore} {
#if TRACY_GPU_ENABLED
    profiler_scope = reinterpret_cast<tracy::VkCtxScope*>(std::malloc(sizeof(tracy::VkCtxScope)));
#endif
    BeginSession();
    priority_pending_ops_thread =
        std::jthread(std::bind_front(&Scheduler::PriorityPendingOpsThread, this));
}

void Scheduler::StartPerfMonitor() {
    // PERF-GT7-024/054: compilation affinity is functional in Release too;
    // do not couple it to the Debug-only performance counters.
    try { compile_monitor_thread = std::jthread([](std::stop_token stop) {
        Common::SetCurrentThreadName("shadGT:CompileMonitor");
        Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
        std::mutex mutex;
        std::condition_variable_any cv;
        std::unique_lock lock{mutex};
        // PERF-SGT-301: the threads that start meanwhile leave the renderer's cores within 2 s.
        for (u32 pass = 1; !stop.stop_requested(); ++pass) {
            cv.wait_for(lock, stop, std::chrono::seconds{2}, [] { return false; });
            if (stop.stop_requested())
                break;
            Common::KeepOffRendererCores();
            if (pass % 5 == 0)
                Common::ConfineDriverCompileThreads();
        }
        Common::ReleaseDriverCompileThreads();
    }); } catch (const std::exception& e) {
        LOG_WARNING(Render_Vulkan, "Compile monitor unavailable: {}", e.what());
    }
#ifndef NDEBUG
    perf_monitor_thread = std::jthread(std::bind_front(&Scheduler::PerfMonitorThread, this));
#endif
}

Scheduler::~Scheduler() {
    if (command_thread.joinable()) {
        command_thread.request_stop();
        ring->Wake();
        command_thread.join();
    }
#if TRACY_GPU_ENABLED
    std::free(profiler_scope);
#endif
}

void Scheduler::EnableCommandThread() {
    if (ring) {
        return;
    }
    ring = std::make_unique<CommandRing>();
    command_thread = std::jthread(std::bind_front(&Scheduler::CommandThread, this));
    LOG_WARNING(Render_Vulkan, "PERF-084: Vulkan commands are made on a command thread");
}

vk::CommandBuffer ReplayCommandBuffer(Scheduler& scheduler, CmdTarget target) {
    if (target == CmdTarget::Upload) {
        return scheduler.OpenUploadCommandBuffer();
    }
    scheduler.primary_clean = false; // the main ring's owner may count on what this sets
    return scheduler.sessions.back().primary;
}

namespace {
thread_local CommandRing* t_thread_ring = nullptr; // MT-002
}

void Scheduler::SetThreadRing(CommandRing* worker_ring) noexcept {
    t_thread_ring = worker_ring;
}

CommandRing* Scheduler::ThreadRing() noexcept {
    return t_thread_ring;
}

std::unique_ptr<CommandRing> Scheduler::NewWorkerRing() const {
    return std::make_unique<CommandRing>();
}

void Scheduler::RecordChunk(CommandRing* worker_ring, u64 start, u64 end) {
    if (start == end) {
        return;
    }
    ASSERT_MSG(ring, "MT-002: chunks need the command thread");
    ring->RecordControl([worker_ring, start, end](Scheduler& scheduler) {
        scheduler.ReplayChunk(*worker_ring, start, end);
    });
}

void Scheduler::ReplayChunk(CommandRing& worker_ring, u64 start, u64 end) {
    while (worker_ring.Published() < end) {
        _mm_pause();
    }
    u64 position = start;
    while (position < end) {
        auto* header = worker_ring.At(position);
        if (header->exec != nullptr) {
            if (Native::LockTime::WhereOn()) { // FEAT-SGT-079 (free20): the hang report
                Native::LockTime::g_seq_now.exec.store(reinterpret_cast<const void*>(header->exec),
                                                       std::memory_order_relaxed);
            }
            header->exec(*this, reinterpret_cast<u8*>(header) + header->fn_offset);
        }
        position += header->size;
    }
    worker_ring.SetReplayed(end);
}

void Scheduler::ReplayOrdered(OrderedChunk* table, u64 mask, u64 from, std::atomic<u64>& consumed,
                              std::atomic<u64>& waits) {
    for (u64 number = from;; ++number) {
        OrderedChunk& chunk = table[number & mask];
        u32 state;
        u32 spins = 0;
        // FEAT-SGT-079 (free20): the hang report's word for the spin, and for the chunk's replay below.
        Native::LockTime::WhereScope where_spin{Native::LockTime::AtSeqSpin, u32(number & 0xffffff)};
        while ((state = chunk.state.load(std::memory_order_acquire)) == 0) {
            if (spins == 0) waits.fetch_add(1, std::memory_order_relaxed);
            if (++spins < 4096) {
                _mm_pause();
            } else {
                std::this_thread::yield();
            }
        }
        if (state == 1) {
            Native::LockTime::SetWhere(Native::LockTime::AtSeqList, u32(number & 0xfffff)); // free20: restored at the scope's end
            ReplayChunk(*chunk.ring, chunk.start, chunk.end);
            sessions.back().primary.executeCommands(*chunk.list);
        }
        chunk.state.store(0, std::memory_order_release);
        consumed.store(number + 1, std::memory_order_release);
        if (state != 1) {
            return;
        }
    }
}

static bool AskTime(u32 spins);
static void AskOwnerPublish(Scheduler::MergeFollow& m, u32 p);

// Whether all the work of jobs before a held label's is run by now, on this thread: every owner's lists that
// hold any (published, by the owner's mark, and none left in its queue), and, with `copies`, the write-back
// copies of the pictures they drew. (The main ring's commands from before it: TakeLabels.)
static bool LabelCovered(const Scheduler::MergeFollow& m, Scheduler::MergeFollow::HeldLabel& label, bool copies) {
    using Follow = Scheduler::MergeFollow;
    using Pipe = AmdGpu::DrawPipe;
    if (!Pipe::JobBooksOn() || Pipe::JobsTaken() - label.job >= Pipe::JobBooksWindow() / 2) return false;
    const u32 owners = std::min<u32>(m.owners, Follow::Owners);
    for (u32 p = 0; p < owners; ++p) {
        if (Pipe::OwnerMark(p) < Pipe::OwnerJobsBefore(p, label.job)) return false; // first: a list is queued before its mark
        const u64 head = m.queue[p].head.load(std::memory_order_acquire);
        for (u64 at = m.queue[p].tail.load(std::memory_order_relaxed); at < head; ++at) {
            const auto& entry = m.queue[p].table[at & (Follow::Size - 1)];
            if (entry.first == 0 || entry.first <= label.job) return false;
        }
    }
    if (!copies) return true;
    if (!label.counted) {
        // All its jobs are recorded: a picture of theirs has been copied, or waits in the queue every owner
        // takes from. Once that is seen empty, the copies counted now hold them all.
        if (m.wb_shared.load(std::memory_order_acquire)) return false;
        for (u32 p = 0; p < owners; ++p) label.copies[p] = m.s5_wb_written[p].load(std::memory_order_acquire);
        label.counted = true;
    }
    for (u32 p = 0; p < owners; ++p) {
        if (m.s5_wb_ran[p].load(std::memory_order_acquire) < label.copies[p]) return false;
    }
    return true;
}

void Scheduler::TakeLabels(MergeFollow& m, u64 run, u64 signal, u64 limit) {
    const u64 through = m.labels_through.load(std::memory_order_relaxed);
    const u64 held = std::min(m.labels_held.load(std::memory_order_acquire), limit);
    const u64 given_up = m.labels_given_up.load(std::memory_order_acquire);
    const u64 submitted = submitted_tick.load(std::memory_order_relaxed);
    u64 at = through;
    for (; at < held; ++at) {
        auto& label = m.labels[at % MergeFollow::LabelRoom]; // (this thread's until it is passed)
        // What the main ring held before it is run in the run open then, or at a submit asked for since.
        if (at < given_up) continue; // (its number is at + 1)
        if (signal != 0 ? label.tick > signal : run < label.run) break;
        // Write-back copies are waited for by one that goes before its own submit only: that submit takes
        // what was recorded by then, as it did before, and a picture may wait for a list long after it.
        if (!LabelCovered(m, label, signal == 0 && label.tick > submitted)) break;
        m.labels_ready = true;
    }
    if (at != through) m.labels_through.store(at, std::memory_order_release);
}

bool Scheduler::SentDone(const Sent& sent) {
    Semaphore& semaphore = sent.split ? *feed_semaphore : work_semaphore;
    if (sent.value == 0 || semaphore.IsFree(sent.value)) return true;
    semaphore.Refresh();
    return semaphore.IsFree(sent.value);
}

void Scheduler::FeedIfDue(MergeFollow& m, u64 run, bool forced, bool waiting) {
    if (m.stops[run & (MergeFollow::Size - 1)].cut.load(std::memory_order_relaxed) == 0) return;
    if (m.labels) TakeLabels(m, run);
    Feed(m, forced, waiting, false);
}

void Scheduler::FeedWhileIdle(MergeFollow& m, CommandRing& commands, u64 position, const std::stop_token& stoken) {
    using Pipe = AmdGpu::DrawPipe;
    const auto from = std::chrono::steady_clock::now();
    u32 spins = 0;
    while (commands.Published() == position && !stoken.stop_requested()) {
        const u64 held = m.labels_held.load(std::memory_order_acquire);
        if (m.unfed_commands == 0 && !m.labels_ready && held == m.labels_through.load(std::memory_order_relaxed)) return;
        if ((spins & 63) == 0) {
            // Those labels' main-ring commands were published before them: none is left to run.
            if (commands.Published() != position) return;
            if (m.labels) TakeLabels(m, ~u64{0}, 0, held);
            Feed(m, false, true, true);
        }
        // An owner whose open list a label waits for is asked for it, as the merges do.
        if (const u64 next = m.labels_through.load(std::memory_order_relaxed); next < held && AskTime(spins)) {
            const u64 job = m.labels[next % MergeFollow::LabelRoom].job;
            for (u32 p = 0; p < m.owners; ++p) {
                if (Pipe::OwnerListOpen(p) && Pipe::OwnerMark(p) < Pipe::OwnerJobsBefore(p, job)) AskOwnerPublish(m, p);
            }
        }
        if (++spins < 4096) {
            _mm_pause();
        } else {
            if (std::chrono::steady_clock::now() - from > std::chrono::milliseconds{20}) return;
            std::this_thread::yield();
        }
    }
}

void Scheduler::Feed(MergeFollow& m, bool forced, bool waiting, bool idle) {
    // The rule: never more than one submit ahead of the one the GPU is in, so its work is there before it
    // runs out; an idle GPU gets a smaller piece, or only the labels whose work is done.
    const u64 IdleMin = idle ? 1 : 32;
    if (m.unfed_commands == 0 && !m.labels_ready) return;
    if (!forced || m.unfed_commands == 0) {
        if (!SentDone(sent_before)) {
            m.not_idle.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (m.unfed_commands < m.feed_min &&
            ((m.unfed_commands < IdleMin && !m.labels_ready) || !SentDone(last_sent))) {
            m.not_enough.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    if (SplitSubmit(m) && waiting) m.splits_waiting.fetch_add(1, std::memory_order_relaxed);
}

void Scheduler::RunRequest(MergeFollow& m, u32 owner, const MergeFollow::Request& request, u64 list_tail,
                           u64 run_start_ns, u64 run) {
    using Follow = MergeFollow;
    const u64 now_ns = u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count());
    // FEAT-SGT-079 (S3): one written while no run was open waited for the run: timed from the
    // run's start, and counted apart.
    const bool parked = request.written_ns < run_start_ns;
    const u64 from = std::max(request.written_ns, run_start_ns);
    const u64 waited = now_ns > from ? now_ns - from : 0;
    if (waited > m.req_wait_max_ns.load(std::memory_order_relaxed)) {
        m.req_wait_max_ns.store(waited, std::memory_order_relaxed); // this thread only
    }
    if (parked) {
        m.req_parked.fetch_add(1, std::memory_order_relaxed);
        const u64 total = now_ns > request.written_ns ? now_ns - request.written_ns : 0;
        if (total > m.req_parked_max_ns.load(std::memory_order_relaxed)) {
            m.req_parked_max_ns.store(total, std::memory_order_relaxed);
        }
    }
    const bool back = request.key < m.last_job;
    const bool past = request.anchor < list_tail;
    if (back) m.req_back.fetch_add(1, std::memory_order_relaxed);
    if (past) m.req_past.fetch_add(1, std::memory_order_relaxed);
    m.req_done[std::min<u32>(request.kind, Follow::KindCount - 1)].fetch_add(1, std::memory_order_relaxed);
    switch (request.kind) {
    case Follow::ListEnd:
        m.ct_spliced[owner] += request.words[1];
        m.pending_ticks.push_back(request.words[0]);
        if (m.ct_feeds && request.words[1] != 0) { // FEAT-SGT-079 (S4): run, not yet submitted
            m.unfed_commands += request.words[1];
            if (m.unfed_oldest_ns == 0) m.unfed_oldest_ns = request.written_ns;
        }
        if (m.seq_feeds) FeedIfDue(m, run);
        break;
    case Follow::FeedPoint:
    case Follow::HandOver:
        if (request.kind == Follow::FeedPoint) {
            m.feed_points.fetch_add(1, std::memory_order_relaxed);
        } else {
            m.handovers.fetch_add(1, std::memory_order_relaxed);
            if (request.words[0] & 1) m.handover_feeds.fetch_add(1, std::memory_order_relaxed);
            if (request.words[0] & 2) m.handover_rotations.fetch_add(1, std::memory_order_relaxed);
            if (back || past) m.handover_moved.fetch_add(1, std::memory_order_relaxed);
        }
        if ((request.words[0] & 64) != 0) {
            // FEAT-SGT-079 (S4): the feed is made here. Only after the main ring's owner's list:
            // its thread ended rendering on the main ring before publishing it, and resets its
            // own idea of the primary's state after writing this record, so a cut here is as a
            // submit at its thread's place would be. Only in the run the record was written in
            // (words[2]: that run + 1): else the main ring's owner recorded more since.
            // Bit 0: the recorder's old rule would have fed; bit 7: a list long enough to submit
            // whatever the GPU does (ChunkFlushCheck).
            if (request.words[0] & 1) m.recorder_would.fetch_add(1, std::memory_order_relaxed);
            if (m.seq_feeds && m.stops[run & (Follow::Size - 1)].cut.load(std::memory_order_relaxed) != 0) {
                FeedIfDue(m, run, (request.words[0] & 128) != 0);
            } else if (owner == Follow::MainOwner && m.unfed_commands != 0) {
                const bool forced = (request.words[0] & 128) != 0;
                if (!forced && m.unfed_commands < m.feed_min) {
                    m.not_enough.fetch_add(1, std::memory_order_relaxed);
                } else if (!forced && !SubmittedWorkDone()) {
                    m.not_idle.fetch_add(1, std::memory_order_relaxed);
                } else if (request.words[2] != run + 1) {
                    m.refused_run.fetch_add(1, std::memory_order_relaxed);
                } else {
                    if (m.labels) TakeLabels(m, run);
                    SplitSubmit(m);
                }
            }
            break;
        }
        if ((request.words[0] & 32) != 0 && m.feed_min != 0) {
            // FEAT-SGT-079 (S3): the feed decided here, in job order, from the commands each
            // owner's hand-overs carried since the last feed (bit 3: the recorder found as many;
            // bit 4: it found the GPU idle; bit 0: it fed, which this follows).
            m.ct_handover_spliced += request.words[1];
            const bool enough = m.ct_handover_spliced - m.ct_fed_through >= m.feed_min;
            const u64 tick = CurrentTick();
            const bool idle = tick > 1 && IsFree(tick - 1);
            if (enough && idle) m.ct_would_feed.fetch_add(1, std::memory_order_relaxed);
            if (enough != ((request.words[0] & 8) != 0)) {
                m.feed_threshold_differs.fetch_add(1, std::memory_order_relaxed);
            }
            if (owner == 0 && enough && idle != ((request.words[0] & 16) != 0)) {
                m.feed_idle_differs.fetch_add(1, std::memory_order_relaxed);
            }
            if (request.words[0] & 1) {
                m.recorder_feeds.fetch_add(1, std::memory_order_relaxed);
                m.ct_fed_through = m.ct_handover_spliced;
            }
        }
        break;
    default:
        if (m.on_request) m.on_request(owner, request);
        break;
    }
    if (m.on_stamp) { // FEAT-SGT-079 (S3): timed
        m.ct_request_ns.fetch_add(u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count()) -
                                      now_ns,
                                  std::memory_order_relaxed);
    }
}

// FEAT-SGT-079 (free16): asks owner p to publish its open list; counted once per ask made.
// Only once a wait has passed its spin (a wait that ends within it asks nothing), then every 256
// turns, and only at level 2 or 3 (FREE_ALT's level-1 windows stay as before).
static bool AskTime(u32 spins) {
    return AmdGpu::DrawPipe::publish_hook.load(std::memory_order_relaxed) && spins >= 4096 && (spins & 255) == 0 &&
           Native::LockTime::FreeLevelOf(AmdGpu::DrawPipe::JobsTaken()) >= 2;
}

static void AskOwnerPublish(Scheduler::MergeFollow& m, u32 p) {
    if (AmdGpu::DrawPipe::PublishAsked(p)) return;
    m.publish_asks.fetch_add(1, std::memory_order_relaxed);
    AmdGpu::DrawPipe::AskPublish(p);
}

// FEAT-SGT-079 (free17; free52: the books have room for more owners than the merge follows today, so "<=")
static_assert(std::tuple_size_v<decltype(Scheduler::MergeFollow::relied)> <= AmdGpu::DrawPipe::BookOwners);

void Scheduler::ReplayMerged(MergeFollow& m, u64 run) {
    // FEAT-SGT-079 (free52, SHADGT_RECORDER_COUNT=3): more than two owners take the N-way pick; with two the
    // two-head merge below stays as it was (kept until the N-way one has had a clean run at three).
    if (m.owners > 2) {
        ReplayMergedN(m, run);
        return;
    }
    using Entry = MergeFollow::Entry;
    MergeFollow::Stop& stop = m.stops[run & (MergeFollow::Size - 1)];
    u32 spins = 0;
    bool waiting = false; // FEAT-SGT-079 (strict): this pick waits for the other owner's list
    std::chrono::steady_clock::time_point wait_from{};
    bool req_waiting = false; // FEAT-SGT-079 (S2): a request waits for the other owner's mark
    std::chrono::steady_clock::time_point req_wait_from{};
    Native::LockTime::FollowClock follow; // FEAT-SGT-079 (LOCKTIME): waits for an owner's list or mark
    // FEAT-SGT-079 (free4): a closed run's heads, moved past the close for an owner whose earlier
    // lists were published after it (free draws: the closer did not wait for the other owner).
    std::array<u64, 2> extended{};
    std::array<u64, MergeFollow::Owners> rq_extended{}; // and their requests anchored up to there
    bool closed_waiting = false;
    std::chrono::steady_clock::time_point closed_wait_from{};
    // While it waits for a list the GPU may run dry: what has run goes then (every 256 turns).
    const auto wait_feed = [&] {
        if (m.seq_feeds && (spins & 255) == 128) FeedIfDue(m, run, false, true);
    };
    for (;;) {
        // FEAT-SGT-079 (late publish test): read before the heads, so a held list published
        // since is in them or shows as a change below.
        const u64 late = m.late_state.load(std::memory_order_acquire);
        // The heads first, then whether the run is closed: lists seen before an open run's
        // close are this run's. A closed run ends at the heads its closer noted.
        std::array<u64, 2> head{m.queue[0].head.load(std::memory_order_acquire),
                                m.queue[1].head.load(std::memory_order_acquire)};
        // FEAT-SGT-079 (S2): the request heads after the list heads: a request is written before
        // the list it goes before is published.
        constexpr u32 owners = 2; // free52: this merge's two (MergeFollow::Owners is the room, now 4)
        std::array<u64, owners> rq_head{};
        for (u32 o = 0; m.requests_on && o < owners; ++o) {
            rq_head[o] = m.requests[o].head.load(std::memory_order_acquire);
        }
        const bool closed = stop.set.load(std::memory_order_acquire) != 0;
        if (closed) {
            head = {std::max(stop.at[0].load(std::memory_order_relaxed), extended[0]),
                    std::max(stop.at[1].load(std::memory_order_relaxed), extended[1])};
            for (u32 o = 0; m.requests_on && o < owners; ++o) {
                rq_head[o] = std::max(stop.rq_at[o].load(std::memory_order_relaxed), rq_extended[o]);
            }
        }
        const std::array<u64, 2> tail{m.queue[0].tail.load(std::memory_order_relaxed),
                                      m.queue[1].tail.load(std::memory_order_relaxed)};
        Entry* a = tail[0] < head[0] ? &m.queue[0].table[tail[0] & (MergeFollow::Size - 1)] : nullptr;
        Entry* b = tail[1] < head[1] ? &m.queue[1].table[tail[1] & (MergeFollow::Size - 1)] : nullptr;
        bool requests_left = false;
        if (m.requests_on) {
            // FEAT-SGT-079 (S2): an owner's next item is its first request once the owner's
            // lists before its anchor have run; then the request goes before that owner's list.
            // The lowest-key request ready at any owner's head, then every other owner is asked.
            const std::array<Entry*, 2> list_head{a, b}; // the list merge's two heads
            std::array<const MergeFollow::Request*, owners> req{};
            std::array<u64, owners> rq_tail{};
            int o_pick = -1;
            for (u32 o = 0; o < owners; ++o) {
                rq_tail[o] = m.requests[o].tail.load(std::memory_order_relaxed);
                requests_left = requests_left || rq_tail[o] < rq_head[o];
                if (rq_tail[o] < rq_head[o]) {
                    const auto& r = m.requests[o].table[rq_tail[o] & (MergeFollow::Size - 1)];
                    if (r.anchor <= tail[o]) {
                        req[o] = &r;
                        if (o_pick < 0 || r.key < req[o_pick]->key) o_pick = int(o);
                    }
                }
            }
            if (o_pick >= 0) {
                const u32 o = u32(o_pick);
                const MergeFollow::Request& r = *req[o];
                bool run_it = true;
                bool other_first = false; // another owner's list is before it in job order
                bool reread = false, mark_short = false, extend = false;
                for (u32 p = 0; p < owners; ++p) {
                    if (p == o || req[p]) {
                        continue; // its request's key is not lower
                    }
                    const Entry* other = p < list_head.size() ? list_head[p] : nullptr;
                    if (other) {
                        if (other->first != 0 && other->key < r.key) {
                            m.req_cross.fetch_add(1, std::memory_order_relaxed);
                            if (closed || AmdGpu::DrawPipe::OwnerMark(o) >= other->need) other_first = true;
                        }
                    } else if (closed && m.free_runs && p < list_head.size()) {
                        // FEAT-SGT-079 (free5): as for a lone list below: the mark, then the owner's
                        // list published past the close, which joins the run if it is before this.
                        const u64 mark = AmdGpu::DrawPipe::OwnerMark(p);
                        const u64 at = std::max(head[p], tail[p]); // an earlier run may have taken past it
                        const u64 live = m.queue[p].head.load(std::memory_order_acquire);
                        if (live > at) {
                            const Entry& next = m.queue[p].table[at & (MergeFollow::Size - 1)];
                            if (next.first != 0 && next.key < r.key) {
                                extended[p] = at + 1;
                                u64 rq = rq_head[p];
                                const u64 rq_live = m.requests[p].head.load(std::memory_order_acquire);
                                while (rq < rq_live &&
                                       m.requests[p].table[rq & (MergeFollow::Size - 1)].anchor <= at + 1) {
                                    ++rq;
                                }
                                rq_extended[p] = rq;
                                extend = true;
                            }
                        } else if (mark < r.need[p]) {
                            mark_short = true;
                        }
                    } else if (!closed) {
                        const u64 mark = AmdGpu::DrawPipe::OwnerMark(p);
                        if (m.queue[p].head.load(std::memory_order_acquire) != head[p] ||
                            m.requests[p].head.load(std::memory_order_acquire) != rq_head[p]) {
                            reread = true;
                        } else if (mark < r.need[p]) {
                            mark_short = true;
                        }
                    }
                }
                if (extend) {
                    m.closed_extended.fetch_add(1, std::memory_order_relaxed); // FEAT-SGT-079 (free5)
                    continue;
                }
                if (reread) {
                    m.rereads.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                if (other_first) {
                    run_it = false;
                } else if (mark_short) {
                    {
                        const auto now = std::chrono::steady_clock::now();
                        if (!req_waiting) {
                            req_waiting = true;
                            req_wait_from = now;
                            m.req_waits.fetch_add(1, std::memory_order_relaxed);
                            // FEAT-SGT-079 (free15): the owners it waits for, with a list open or none.
                            bool open = false;
                            for (u32 p = 0; p < owners; ++p) {
                                open = open || (p != o && AmdGpu::DrawPipe::OwnerListOpen(p));
                            }
                            m.req_wait_open[open ? 0 : 1].fetch_add(1, std::memory_order_relaxed);
                        }
                        // FEAT-SGT-079 (free16): an owner waited for with a list open is asked to publish it
                        // (at its next job boundary, turn wait or sleep); asked again while the wait lasts.
                        if (AskTime(spins)) {
                            for (u32 p = 0; p < owners; ++p) {
                                if (p != o && AmdGpu::DrawPipe::OwnerListOpen(p)) AskOwnerPublish(m, p);
                            }
                        }
                        if (u64(std::chrono::duration_cast<std::chrono::nanoseconds>(now - req_wait_from)
                                    .count()) < MergeFollow::FollowWaitNs) {
                            wait_feed();
                            follow.Wait(); // FEAT-SGT-079 (LOCKTIME)
                            if (++spins < 4096) {
                                _mm_pause();
                            } else {
                                std::this_thread::yield();
                            }
                            continue;
                        }
                        m.req_timeouts.fetch_add(1, std::memory_order_relaxed);
                        LostBook::Add(LostBook::RequestWaits); // FEAT-SGT-079 (free15)
                        run_it = true;
                    }
                }
                if (run_it) {
                    follow.Done();
                    LostBook::Add(LostBook::Requests); // FEAT-SGT-079 (free15)
                    RunRequest(m, o, r, tail[o], stop.opened_ns.load(std::memory_order_relaxed), run);
                    m.requests[o].tail.store(rq_tail[o] + 1, std::memory_order_release);
                    spins = 0;
                    req_waiting = false;
                    continue;
                }
                if (other_first) {
                    (o == 0 ? a : b) = nullptr; // this owner's list waits behind its request (two heads here)
                }
            }
        }
        if (!a && !b) {
            if (closed && !requests_left) {
                follow.Done();
                if (stop.cut.load(std::memory_order_relaxed) != 0) primary_clean = true;
                m.runs_done.store(run + 1, std::memory_order_release);
                return;
            }
            if (spins == 0) m.waits.fetch_add(1, std::memory_order_relaxed);
            wait_feed();
            follow.Wait(); // FEAT-SGT-079 (LOCKTIME)
            if (++spins < 4096) {
                _mm_pause();
            } else {
                std::this_thread::yield();
            }
            continue;
        }
        int pick = -1;
        u32 reason = 0; // why the merge did not decide: 0 not ready, 2 same key, 3 no number
        const Entry* short_pick = nullptr; // FEAT-SGT-079 (check)
        u32 why = 4; // FEAT-SGT-079 (free8): how the pick was made (phase_back_why)
        if (a && b) {
            if (a->first == 0 || b->first == 0) {
                reason = 3;
            } else if (a->key == b->key) {
                reason = 2;
            } else {
                pick = a->key < b->key ? 0 : 1;
                why = 0;
            }
        } else {
            const int lone = a ? 0 : 1;
            const Entry* entry = a ? a : b;
            if (entry->first == 0) {
                reason = 3;
            } else if (closed && m.free_runs) {
                // FEAT-SGT-079 (free5): out of turn a closed run's frozen heads do not hold every list
                // the other owner published before this one. Its mark counts lists published, not
                // lists in this run: a list published after the close (past the frozen head) raises
                // the mark as well, and free4 took the lone list on the mark alone, before that list
                // (vk_scheduler.cpp, the closed branch; 50 lists out of job order in 10 s at level 3).
                // So the mark first (an owner stores it after its list's queue head), then the other
                // owner's queue past the frozen head: its next list joins this run if it is before
                // this one (one at a time, with its requests anchored up to it); a later one, or the
                // mark covering this list's need with nothing before it published, lets this list go.
                // Otherwise wait for it up to the follow cap.
                const u32 other = 1 - lone;
                const u64 mark = AmdGpu::DrawPipe::OwnerMark(other);
                const u64 at = std::max(head[other], tail[other]); // an earlier run may have taken past it
                const u64 live = m.queue[other].head.load(std::memory_order_acquire);
                if (live > at) {
                    const Entry& next = m.queue[other].table[at & (MergeFollow::Size - 1)];
                    if (next.first != 0 && next.key < entry->key) {
                        extended[other] = at + 1;
                        if (m.requests_on) {
                            u64 rq = rq_head[other];
                            const u64 rq_live = m.requests[other].head.load(std::memory_order_acquire);
                            while (rq < rq_live &&
                                   m.requests[other].table[rq & (MergeFollow::Size - 1)].anchor <= at + 1) {
                                ++rq;
                            }
                            rq_extended[other] = rq;
                        }
                        m.closed_extended.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }
                }
                if (live > at || mark >= entry->need) {
                    pick = lone; // nothing of the other owner before this list is left out of the run
                    why = 2;
                    // FEAT-SGT-079 (free17): what the other owner's mark was relied on for.
                    if (live <= at) m.relied[other] = std::max(m.relied[other], entry->need);
                } else {
                    const auto now = std::chrono::steady_clock::now();
                    if (!closed_waiting) {
                        closed_waiting = true;
                        closed_wait_from = now;
                        m.closed_waits.fetch_add(1, std::memory_order_relaxed);
                    }
                    if (AskTime(spins) &&
                        AmdGpu::DrawPipe::OwnerListOpen(other)) {
                        AskOwnerPublish(m, other); // FEAT-SGT-079 (free16)
                    }
                    if (u64(std::chrono::duration_cast<std::chrono::nanoseconds>(now - closed_wait_from).count()) <
                        MergeFollow::FollowWaitNs) {
                        wait_feed();
                        follow.Wait(); // FEAT-SGT-079 (LOCKTIME)
                        if (++spins < 4096) {
                            _mm_pause();
                        } else {
                            std::this_thread::yield();
                        }
                        continue;
                    }
                    m.closed_wait_timeouts.fetch_add(1, std::memory_order_relaxed);
                    closed_waiting = false;
                    pick = lone; // as before: counted below as a short pick
                    short_pick = entry;
                    why = 3;
                }
            } else if (closed) {
                pick = lone; // nothing more comes in this run
                why = 2;
                // FEAT-SGT-079 (check): the other owner's earlier jobs are not in this run.
                if (AmdGpu::DrawPipe::OwnerMark(1 - lone) < entry->need) short_pick = entry;
            } else {
                // The other owner's mark, then its queue again: a list it published meanwhile
                // may be from before this one.
                const u64 mark = AmdGpu::DrawPipe::OwnerMark(1 - lone);
                if (m.queue[1 - lone].head.load(std::memory_order_acquire) != head[1 - lone]) {
                    m.rereads.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                if (mark >= entry->need) {
                    pick = lone;
                    why = 1;
                    // FEAT-SGT-079 (free17): the other owner's jobs before this list, taken as published.
                    m.relied[1 - lone] = std::max(m.relied[1 - lone], entry->need);
                }
            }
        }
        Entry* chosen = pick == 0 ? a : pick == 1 ? b : nullptr;
        bool timed_out = false;
        if (m.strict && !chosen && reason == 0) {
            // FEAT-SGT-079 (strict): a lone list in an open run, and the other owner has jobs
            // from before it not published yet: wait for its list, its mark or the run's close.
            const auto now = std::chrono::steady_clock::now();
            if (!waiting) {
                waiting = true;
                wait_from = now;
                m.follow_waits.fetch_add(1, std::memory_order_relaxed);
            }
            // FEAT-SGT-079 (free16): the owner with no list in the queue, if it has one open, publishes it.
            if (AskTime(spins)) {
                if (!a && AmdGpu::DrawPipe::OwnerListOpen(0)) AskOwnerPublish(m, 0);
                if (!b && AmdGpu::DrawPipe::OwnerListOpen(1)) AskOwnerPublish(m, 1);
            }
            if (u64(std::chrono::duration_cast<std::chrono::nanoseconds>(now - wait_from).count()) <
                    MergeFollow::FollowWaitNs ||
                (late & 1) != 0 || m.late_state.load(std::memory_order_acquire) != late) {
                wait_feed();
                follow.Wait(); // FEAT-SGT-079 (LOCKTIME)
                if (++spins < 4096) {
                    _mm_pause();
                } else {
                    std::this_thread::yield();
                }
                continue;
            }
            timed_out = true; // publish order for this pick, as without the switch
        }
        if (!chosen || (chosen->seq != m.consumed && !m.strict)) {
            // Publish order instead, counted by reason.
            Entry* next = a && a->seq == m.consumed ? a : b && b->seq == m.consumed ? b : nullptr;
            if (!next) {
                // The list next in publish order is not there yet.
                wait_feed();
                follow.Wait(); // FEAT-SGT-079 (LOCKTIME)
                if (++spins < 4096) {
                    _mm_pause();
                } else {
                    std::this_thread::yield();
                }
                continue;
            }
            m.fallback[chosen ? 1 : reason].fetch_add(1, std::memory_order_relaxed);
            if (timed_out) m.follow_timeouts.fetch_add(1, std::memory_order_relaxed);
            chosen = next;
            why = timed_out ? 3 : 4;
            pick = next == a ? 0 : 1;
        } else {
            m.picks.fetch_add(1, std::memory_order_relaxed);
        }
        spins = 0;
        waiting = false;
        closed_waiting = false; // FEAT-SGT-079 (free4)
        // FEAT-SGT-079 (free15): the list's tags for the lost book: wholly before the last job run,
        // holding it, raised key, HUD, closed run, mark short.
        u32 tags = 0;
        if (chosen->first != 0) {
            tags |= chosen->last < m.last_job ? 1u : 0u;
            tags |= chosen->first < m.last_job && chosen->last > m.last_job ? 2u : 0u;
            tags |= chosen->key > chosen->first ? 4u : 0u;
        }
        tags |= (chosen->tags & MergeFollow::TagHud) ? 8u : 0u;
        tags |= closed ? 16u : 0u;
        tags |= chosen == short_pick ? 32u : 0u;
        // free15: a HUD list runs after its owner's later jobs by design (PublishOrdered's count
        // exempts it too): counted apart, not as out of order.
        const bool hud_late = (chosen->tags & MergeFollow::TagHud) && chosen->first != 0 && chosen->first < m.last_job;
        if (hud_late) {
            m.hud_late.fetch_add(1, std::memory_order_relaxed);
            if (chosen->last < m.last_job) m.hud_late_whole.fetch_add(1, std::memory_order_relaxed);
        }
        if (chosen->first != 0 && !hud_late) {
            if (chosen->first < m.last_job) {
                m.back.fetch_add(1, std::memory_order_relaxed);
                m.phase_back.fetch_add(1, std::memory_order_relaxed); // FEAT-SGT-079 (free5)
                m.phase_back_why[why].fetch_add(1, std::memory_order_relaxed); // free8
                // free8: wholly before the last job run (a list run late), or only overlapping it.
                if (chosen->last < m.last_job) m.phase_back_whole.fetch_add(1, std::memory_order_relaxed);
                // free9: the first few, whole (the phase line prints them).
                // free13: once full, a list wholly before the last job run takes an overlapping one's place.
                u32 n = m.back_samples.load(std::memory_order_relaxed);
                u32 slot = n;
                if (n >= MergeFollow::BackSamples && chosen->last < m.last_job) {
                    for (u32 i = 0; i < MergeFollow::BackSamples; ++i) {
                        if (m.back_sample[i][2].load(std::memory_order_relaxed) >=
                            m.back_sample[i][4].load(std::memory_order_relaxed)) {
                            slot = i;
                            n = MergeFollow::BackSamples - 1;
                            break;
                        }
                    }
                }
                if (slot < MergeFollow::BackSamples) {
                    auto& s = m.back_sample[slot];
                    s[0].store(u64(pick) << 8 | why, std::memory_order_relaxed);
                    s[1].store(chosen->first, std::memory_order_relaxed);
                    s[2].store(chosen->last, std::memory_order_relaxed);
                    s[3].store(chosen->key, std::memory_order_relaxed);
                    s[4].store(m.last_job, std::memory_order_relaxed);
                    s[5].store(u64(m.last_owner) << 1 | (closed ? 1 : 0), std::memory_order_relaxed);
                    m.back_samples.store(n + 1, std::memory_order_release);
                }
            }
            if (chosen->last > m.last_job) m.last_owner = u32(pick); // free9
            m.phase_lists.fetch_add(1, std::memory_order_relaxed); // FEAT-SGT-079 (free5)
            if (chosen == short_pick) m.closed_short.fetch_add(1, std::memory_order_relaxed);
            // FEAT-SGT-079 (checks): wholly before the last job run, or holding it.
            if (chosen->last < m.last_job) m.back_whole.fetch_add(1, std::memory_order_relaxed);
            if (chosen->first < m.last_job && chosen->last > m.last_job) {
                m.overlap.fetch_add(1, std::memory_order_relaxed);
            }
            m.last_job = std::max(m.last_job, chosen->last);
        } else if (hud_late) {
            m.phase_lists.fetch_add(1, std::memory_order_relaxed);
            if (chosen->last > m.last_job) m.last_owner = u32(pick);
            m.last_job = std::max(m.last_job, chosen->last);
        }
        // FEAT-SGT-079 (free17): a list holding a job its owner's mark was relied on for as published
        // (a lone list of the other owner went on that mark before it): a mark that lied. Must be 0.
        if (chosen->first != 0 && u32(pick) < m.relied.size() &&
            AmdGpu::DrawPipe::OwnerJobsBefore(u32(pick), chosen->first) < m.relied[pick]) {
            if (m.mark_lies[pick].fetch_add(1, std::memory_order_relaxed) < 4) {
                LOG_WARNING(Render_Vulkan,
                            "FEAT-SGT-079 free17: a mark that lied: owner {} list jobs {}-{} run after that owner's "
                            "mark was relied on for {} of its jobs (this list's first is after {}); mark from the "
                            "book {}", pick, chosen->first, chosen->last, m.relied[pick],
                            AmdGpu::DrawPipe::OwnerJobsBefore(u32(pick), chosen->first),
                            AmdGpu::DrawPipe::book_on.load(std::memory_order_relaxed) ? "yes" : "no");
            }
        }
        follow.Done();
        LostBook::NoteList(u32(pick), why, tags, chosen->first, chosen->last, chosen->key); // free15
        LostBook::Add(LostBook::Lists);
        for (u32 bit = 0; bit < 6; ++bit) {
            static constexpr LostBook::Count kTagCount[6] = {LostBook::Whole, LostBook::Overlap, LostBook::Raised,
                                                             LostBook::Hud, LostBook::ClosedRun, LostBook::ShortPick};
            if (tags & (1u << bit)) LostBook::Add(kTagCount[bit]);
        }
        if (why == 1) LostBook::Add(LostBook::ByMark);
        // FEAT-SGT-079 (free20): the hang report names the list the sequencer is in (owner, last job).
        Native::LockTime::WhereScope where_list{Native::LockTime::AtSeqList,
                                                (u32(pick) & 0xf) << 20 | u32(chosen->last & 0xfffff)};
        if (Native::LockTime::WhereOn()) { // and in full, on the report's own line
            Native::LockTime::g_seq_now.owner.store(u64(pick), std::memory_order_relaxed);
            Native::LockTime::g_seq_now.first.store(chosen->first, std::memory_order_relaxed);
            Native::LockTime::g_seq_now.last.store(chosen->last, std::memory_order_relaxed);
        }
        // FEAT-SGT-079 (free25): the list its commands' checkpoints are given as it is replayed.
        LostBook::t_list_owner = u32(pick), LostBook::t_list_first = chosen->first, LostBook::t_list_last = chosen->last;
        LostBook::LocBeforeList(); // FEAT-SGT-079 (free56): the locator's list stamps
        ReplayChunk(*chosen->ring, chosen->start, chosen->end);
        LostBook::t_list_owner = ~0u;
        LostBook::Checkpoint(sessions.back().primary, u32(pick), chosen->first, chosen->last, false); // free15
        LostBook::LocList(sessions.back().primary, true, u32(pick), chosen->first, chosen->last);
        if (LostBook::list_checks.load(std::memory_order_relaxed)) { // free56: the list's life
            LostBook::ListRun(static_cast<VkCommandBuffer>(*chosen->list),
                              static_cast<VkCommandBuffer>(sessions.back().primary));
        }
        sessions.back().primary.executeCommands(*chosen->list);
        LostBook::LocList(sessions.back().primary, false, u32(pick), chosen->first, chosen->last);
        LostBook::Checkpoint(sessions.back().primary, u32(pick), chosen->first, chosen->last, true);
        if (chosen->seq == m.consumed) {
            ++m.consumed;
            // FEAT-SGT-079 (strict): lists already run ahead of publish order are passed over,
            // so `consumed` stays the lowest seq not run (always published, at a queue's head).
            for (auto it = m.ran_ahead.begin(); it != m.ran_ahead.end();) {
                if (*it == m.consumed) {
                    m.ran_ahead.erase(it);
                    ++m.consumed;
                    it = m.ran_ahead.begin();
                } else {
                    ++it;
                }
            }
        } else {
            m.ran_ahead.push_back(chosen->seq); // strict only
        }
        if (m.stamps[pick].signal) {
            m.stamps[pick].executed = tail[pick] + 1;
            m.pending_guess.push_back(chosen->guess);
        }
        m.queue[pick].tail.store(tail[pick] + 1, std::memory_order_release);
    }
}

// FEAT-SGT-079 (free52, SHADGT_RECORDER_COUNT=3): the merge for more than two owners. The rules are the
// two-head merge's, over every owner:
// - a head with no job number: publish order (reason 3);
// - else the lowest key among the heads; a tie: publish order (reason 2);
// - every owner with no head is asked what a lone list asks of the other owner: open run, its queue again
//   (a reread) and its mark against the list's need of it; closed run with free runs, its list published past
//   the close (joins the run if before this one) or its mark, else a wait up to the follow cap; closed run
//   without, nothing more comes (counted short if the mark is short).
// With two owners these are the two-head merge's decisions; that merge is kept for two (see ReplayMerged).
void Scheduler::ReplayMergedN(MergeFollow& m, u64 run) {
    using Entry = MergeFollow::Entry;
    constexpr u32 Cap = MergeFollow::Owners;
    const u32 owners = std::min(m.owners, Cap);
    MergeFollow::Stop& stop = m.stops[run & (MergeFollow::Size - 1)];
    u32 spins = 0;
    bool waiting = false;
    std::chrono::steady_clock::time_point wait_from{};
    bool req_waiting = false;
    std::chrono::steady_clock::time_point req_wait_from{};
    Native::LockTime::FollowClock follow;
    std::array<u64, Cap> extended{};
    std::array<u64, Cap> rq_extended{};
    bool closed_waiting = false;
    std::chrono::steady_clock::time_point closed_wait_from{};
    const auto spin = [&] {
        if (m.seq_feeds && (spins & 255) == 128) FeedIfDue(m, run, false, true); // as the two-head merge
        follow.Wait(); // FEAT-SGT-079 (LOCKTIME)
        if (++spins < 4096) {
            _mm_pause();
        } else {
            std::this_thread::yield();
        }
    };
    // An owner's list published past a closed run's frozen head joins the run, with its requests anchored up to it.
    const auto extend_to = [&](u32 p, u64 at) {
        extended[p] = at + 1;
        if (m.requests_on) {
            u64 rq = std::max(stop.rq_at[p].load(std::memory_order_relaxed), rq_extended[p]);
            const u64 rq_live = m.requests[p].head.load(std::memory_order_acquire);
            while (rq < rq_live && m.requests[p].table[rq & (MergeFollow::Size - 1)].anchor <= at + 1) {
                ++rq;
            }
            rq_extended[p] = rq;
        }
        m.closed_extended.fetch_add(1, std::memory_order_relaxed);
    };
    for (;;) {
        const u64 late = m.late_state.load(std::memory_order_acquire);
        std::array<u64, Cap> head{}, rq_head{}, tail{};
        for (u32 o = 0; o < owners; ++o) head[o] = m.queue[o].head.load(std::memory_order_acquire);
        for (u32 o = 0; m.requests_on && o < owners; ++o) rq_head[o] = m.requests[o].head.load(std::memory_order_acquire);
        const bool closed = stop.set.load(std::memory_order_acquire) != 0;
        if (closed) {
            for (u32 o = 0; o < owners; ++o) {
                head[o] = std::max(stop.at[o].load(std::memory_order_relaxed), extended[o]);
                if (m.requests_on) rq_head[o] = std::max(stop.rq_at[o].load(std::memory_order_relaxed), rq_extended[o]);
            }
        }
        std::array<Entry*, Cap> heads{};
        for (u32 o = 0; o < owners; ++o) {
            tail[o] = m.queue[o].tail.load(std::memory_order_relaxed);
            heads[o] = tail[o] < head[o] ? &m.queue[o].table[tail[o] & (MergeFollow::Size - 1)] : nullptr;
        }
        bool requests_left = false;
        if (m.requests_on) {
            // As the two-head merge: the lowest-key request ready at any owner's head, against every other owner.
            std::array<const MergeFollow::Request*, Cap> req{};
            std::array<u64, Cap> rq_tail{};
            int o_pick = -1;
            for (u32 o = 0; o < owners; ++o) {
                rq_tail[o] = m.requests[o].tail.load(std::memory_order_relaxed);
                requests_left = requests_left || rq_tail[o] < rq_head[o];
                if (rq_tail[o] < rq_head[o]) {
                    const auto& r = m.requests[o].table[rq_tail[o] & (MergeFollow::Size - 1)];
                    if (r.anchor <= tail[o]) {
                        req[o] = &r;
                        if (o_pick < 0 || r.key < req[o_pick]->key) o_pick = int(o);
                    }
                }
            }
            if (o_pick >= 0) {
                const u32 o = u32(o_pick);
                const MergeFollow::Request& r = *req[o];
                bool other_first = false, reread = false, mark_short = false, extend = false;
                for (u32 p = 0; p < owners; ++p) {
                    if (p == o || req[p]) continue;
                    if (const Entry* other = heads[p]) {
                        if (other->first != 0 && other->key < r.key) {
                            m.req_cross.fetch_add(1, std::memory_order_relaxed);
                            // the other list's need of this request's owner (two owners: its `need`)
                            if (closed || AmdGpu::DrawPipe::OwnerMark(o) >= other->needs[o]) other_first = true;
                        }
                    } else if (closed && m.free_runs) {
                        const u64 at = std::max(head[p], tail[p]);
                        if (m.queue[p].head.load(std::memory_order_acquire) > at) {
                            const Entry& next = m.queue[p].table[at & (MergeFollow::Size - 1)];
                            if (next.first != 0 && next.key < r.key) {
                                extend_to(p, at);
                                extend = true;
                            }
                        } else if (AmdGpu::DrawPipe::OwnerMark(p) < r.need[p]) {
                            mark_short = true;
                        }
                    } else if (!closed) {
                        const u64 mark = AmdGpu::DrawPipe::OwnerMark(p);
                        if (m.queue[p].head.load(std::memory_order_acquire) != head[p] ||
                            m.requests[p].head.load(std::memory_order_acquire) != rq_head[p]) {
                            reread = true;
                        } else if (mark < r.need[p]) {
                            mark_short = true;
                        }
                    }
                }
                if (extend) continue;
                if (reread) {
                    m.rereads.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                bool run_it = !other_first;
                if (run_it && mark_short) {
                    const auto now = std::chrono::steady_clock::now();
                    if (!req_waiting) {
                        req_waiting = true;
                        req_wait_from = now;
                        m.req_waits.fetch_add(1, std::memory_order_relaxed);
                        bool open = false;
                        for (u32 p = 0; p < owners; ++p) open = open || (p != o && AmdGpu::DrawPipe::OwnerListOpen(p));
                        m.req_wait_open[open ? 0 : 1].fetch_add(1, std::memory_order_relaxed);
                    }
                    if (AskTime(spins)) {
                        for (u32 p = 0; p < owners; ++p) {
                            if (p != o && AmdGpu::DrawPipe::OwnerListOpen(p)) AskOwnerPublish(m, p);
                        }
                    }
                    if (u64(std::chrono::duration_cast<std::chrono::nanoseconds>(now - req_wait_from).count()) <
                        MergeFollow::FollowWaitNs) {
                        spin();
                        continue;
                    }
                    m.req_timeouts.fetch_add(1, std::memory_order_relaxed);
                    LostBook::Add(LostBook::RequestWaits);
                }
                if (run_it) {
                    follow.Done();
                    LostBook::Add(LostBook::Requests);
                    RunRequest(m, o, r, tail[o], stop.opened_ns.load(std::memory_order_relaxed), run);
                    m.requests[o].tail.store(rq_tail[o] + 1, std::memory_order_release);
                    spins = 0;
                    req_waiting = false;
                    continue;
                }
                heads[o] = nullptr; // this owner's list waits behind its request
            }
        }
        u32 present = 0;
        for (u32 o = 0; o < owners; ++o) present += heads[o] != nullptr;
        if (present == 0) {
            if (closed && !requests_left) {
                follow.Done();
                if (stop.cut.load(std::memory_order_relaxed) != 0) primary_clean = true;
                m.runs_done.store(run + 1, std::memory_order_release);
                return;
            }
            if (spins == 0) m.waits.fetch_add(1, std::memory_order_relaxed);
            spin();
            continue;
        }
        int pick = -1;
        u32 reason = 0; // why the merge did not decide: 0 not ready, 2 same key, 3 no number
        const Entry* short_pick = nullptr;
        u32 why = 4;
        int low = -1;
        bool tie = false;
        for (u32 o = 0; o < owners; ++o) {
            const Entry* e = heads[o];
            if (!e) continue;
            if (e->first == 0) {
                reason = 3;
                break;
            }
            if (low < 0 || e->key < heads[low]->key) {
                low = int(o);
                tie = false;
            } else if (e->key == heads[low]->key) {
                tie = true;
            }
        }
        if (reason == 0 && tie) reason = 2;
        if (reason == 0) {
            const Entry* entry = heads[low];
            // Every owner with no head, as a lone list's other owner. The relied-on marks are kept until the pick.
            std::array<u64, Cap> rely{};
            bool reread = false, extended_now = false, not_ready = false, closed_short_wait = false;
            for (u32 p = 0; p < owners && !reread && !extended_now; ++p) {
                if (heads[p]) continue;
                const u64 need = entry->needs[p];
                if (closed && m.free_runs) {
                    const u64 mark = AmdGpu::DrawPipe::OwnerMark(p);
                    const u64 at = std::max(head[p], tail[p]);
                    const u64 live = m.queue[p].head.load(std::memory_order_acquire);
                    if (live > at) {
                        const Entry& next = m.queue[p].table[at & (MergeFollow::Size - 1)];
                        if (next.first != 0 && next.key < entry->key) {
                            extend_to(p, at);
                            extended_now = true;
                            continue;
                        }
                    }
                    if (live > at || mark >= need) {
                        if (live <= at) rely[p] = need;
                    } else {
                        closed_short_wait = true;
                    }
                } else if (closed) {
                    if (AmdGpu::DrawPipe::OwnerMark(p) < need) short_pick = entry;
                } else {
                    const u64 mark = AmdGpu::DrawPipe::OwnerMark(p);
                    if (m.queue[p].head.load(std::memory_order_acquire) != head[p]) {
                        reread = true;
                    } else if (mark >= need) {
                        rely[p] = need;
                    } else {
                        not_ready = true;
                    }
                }
            }
            if (extended_now) continue;
            if (reread) {
                m.rereads.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            if (closed && m.free_runs && closed_short_wait) {
                const auto now = std::chrono::steady_clock::now();
                if (!closed_waiting) {
                    closed_waiting = true;
                    closed_wait_from = now;
                    m.closed_waits.fetch_add(1, std::memory_order_relaxed);
                }
                if (AskTime(spins)) {
                    for (u32 p = 0; p < owners; ++p) {
                        if (!heads[p] && AmdGpu::DrawPipe::OwnerListOpen(p)) AskOwnerPublish(m, p);
                    }
                }
                if (u64(std::chrono::duration_cast<std::chrono::nanoseconds>(now - closed_wait_from).count()) <
                    MergeFollow::FollowWaitNs) {
                    spin();
                    continue;
                }
                m.closed_wait_timeouts.fetch_add(1, std::memory_order_relaxed);
                closed_waiting = false;
                pick = low; // as the two-head merge: counted as a short pick
                short_pick = entry;
                why = 3;
            } else if (!not_ready) {
                pick = low;
                // As the two-head merge: every owner with a head, by key (0); else a closed run (2) or the
                // other owners' marks (1).
                why = present == owners ? 0 : closed ? 2 : 1;
                for (u32 p = 0; p < owners; ++p) m.relied[p] = std::max(m.relied[p], rely[p]);
            }
        }
        Entry* chosen = pick >= 0 ? heads[pick] : nullptr;
        bool timed_out = false;
        if (m.strict && !chosen && reason == 0) {
            const auto now = std::chrono::steady_clock::now();
            if (!waiting) {
                waiting = true;
                wait_from = now;
                m.follow_waits.fetch_add(1, std::memory_order_relaxed);
            }
            if (AskTime(spins)) {
                for (u32 p = 0; p < owners; ++p) {
                    if (!heads[p] && AmdGpu::DrawPipe::OwnerListOpen(p)) AskOwnerPublish(m, p);
                }
            }
            if (u64(std::chrono::duration_cast<std::chrono::nanoseconds>(now - wait_from).count()) <
                    MergeFollow::FollowWaitNs ||
                (late & 1) != 0 || m.late_state.load(std::memory_order_acquire) != late) {
                spin();
                continue;
            }
            timed_out = true;
        }
        if (!chosen || (chosen->seq != m.consumed && !m.strict)) {
            // Publish order instead, counted by reason.
            int next = -1;
            for (u32 o = 0; o < owners && next < 0; ++o) {
                if (heads[o] && heads[o]->seq == m.consumed) next = int(o);
            }
            if (next < 0) {
                spin();
                continue;
            }
            m.fallback[chosen ? 1 : reason].fetch_add(1, std::memory_order_relaxed);
            if (timed_out) m.follow_timeouts.fetch_add(1, std::memory_order_relaxed);
            chosen = heads[next];
            why = timed_out ? 3 : 4;
            pick = next;
        } else {
            m.picks.fetch_add(1, std::memory_order_relaxed);
        }
        spins = 0;
        waiting = false;
        closed_waiting = false;
        // From here as the two-head merge, by the picked owner's index.
        u32 tags = 0;
        if (chosen->first != 0) {
            tags |= chosen->last < m.last_job ? 1u : 0u;
            tags |= chosen->first < m.last_job && chosen->last > m.last_job ? 2u : 0u;
            tags |= chosen->key > chosen->first ? 4u : 0u;
        }
        tags |= (chosen->tags & MergeFollow::TagHud) ? 8u : 0u;
        tags |= closed ? 16u : 0u;
        tags |= chosen == short_pick ? 32u : 0u;
        const bool hud_late = (chosen->tags & MergeFollow::TagHud) && chosen->first != 0 && chosen->first < m.last_job;
        if (hud_late) {
            m.hud_late.fetch_add(1, std::memory_order_relaxed);
            if (chosen->last < m.last_job) m.hud_late_whole.fetch_add(1, std::memory_order_relaxed);
        }
        if (chosen->first != 0 && !hud_late) {
            if (chosen->first < m.last_job) {
                m.back.fetch_add(1, std::memory_order_relaxed);
                m.phase_back.fetch_add(1, std::memory_order_relaxed);
                m.phase_back_why[why].fetch_add(1, std::memory_order_relaxed);
                if (chosen->last < m.last_job) m.phase_back_whole.fetch_add(1, std::memory_order_relaxed);
                u32 n = m.back_samples.load(std::memory_order_relaxed);
                u32 slot = n;
                if (n >= MergeFollow::BackSamples && chosen->last < m.last_job) {
                    for (u32 i = 0; i < MergeFollow::BackSamples; ++i) {
                        if (m.back_sample[i][2].load(std::memory_order_relaxed) >=
                            m.back_sample[i][4].load(std::memory_order_relaxed)) {
                            slot = i;
                            n = MergeFollow::BackSamples - 1;
                            break;
                        }
                    }
                }
                if (slot < MergeFollow::BackSamples) {
                    auto& s = m.back_sample[slot];
                    s[0].store(u64(pick) << 8 | why, std::memory_order_relaxed);
                    s[1].store(chosen->first, std::memory_order_relaxed);
                    s[2].store(chosen->last, std::memory_order_relaxed);
                    s[3].store(chosen->key, std::memory_order_relaxed);
                    s[4].store(m.last_job, std::memory_order_relaxed);
                    s[5].store(u64(m.last_owner) << 1 | (closed ? 1 : 0), std::memory_order_relaxed);
                    m.back_samples.store(n + 1, std::memory_order_release);
                }
            }
            if (chosen->last > m.last_job) m.last_owner = u32(pick);
            m.phase_lists.fetch_add(1, std::memory_order_relaxed);
            if (chosen == short_pick) m.closed_short.fetch_add(1, std::memory_order_relaxed);
            if (chosen->last < m.last_job) m.back_whole.fetch_add(1, std::memory_order_relaxed);
            if (chosen->first < m.last_job && chosen->last > m.last_job) {
                m.overlap.fetch_add(1, std::memory_order_relaxed);
            }
            m.last_job = std::max(m.last_job, chosen->last);
        } else if (hud_late) {
            m.phase_lists.fetch_add(1, std::memory_order_relaxed);
            if (chosen->last > m.last_job) m.last_owner = u32(pick);
            m.last_job = std::max(m.last_job, chosen->last);
        }
        if (chosen->first != 0 && AmdGpu::DrawPipe::OwnerJobsBefore(u32(pick), chosen->first) < m.relied[pick]) {
            if (m.mark_lies[pick].fetch_add(1, std::memory_order_relaxed) < 4) {
                LOG_WARNING(Render_Vulkan,
                            "FEAT-SGT-079 free17: a mark that lied: owner {} list jobs {}-{} run after that owner's "
                            "mark was relied on for {} of its jobs (this list's first is after {}); mark from the "
                            "book {}", pick, chosen->first, chosen->last, m.relied[pick],
                            AmdGpu::DrawPipe::OwnerJobsBefore(u32(pick), chosen->first),
                            AmdGpu::DrawPipe::book_on.load(std::memory_order_relaxed) ? "yes" : "no");
            }
        }
        follow.Done();
        LostBook::NoteList(u32(pick), why, tags, chosen->first, chosen->last, chosen->key);
        LostBook::Add(LostBook::Lists);
        for (u32 bit = 0; bit < 6; ++bit) {
            static constexpr LostBook::Count kTagCount[6] = {LostBook::Whole, LostBook::Overlap, LostBook::Raised,
                                                             LostBook::Hud, LostBook::ClosedRun, LostBook::ShortPick};
            if (tags & (1u << bit)) LostBook::Add(kTagCount[bit]);
        }
        if (why == 1) LostBook::Add(LostBook::ByMark);
        Native::LockTime::WhereScope where_list{Native::LockTime::AtSeqList,
                                                (u32(pick) & 0xf) << 20 | u32(chosen->last & 0xfffff)};
        if (Native::LockTime::WhereOn()) {
            Native::LockTime::g_seq_now.owner.store(u64(pick), std::memory_order_relaxed);
            Native::LockTime::g_seq_now.first.store(chosen->first, std::memory_order_relaxed);
            Native::LockTime::g_seq_now.last.store(chosen->last, std::memory_order_relaxed);
        }
        LostBook::t_list_owner = u32(pick), LostBook::t_list_first = chosen->first, LostBook::t_list_last = chosen->last;
        LostBook::LocBeforeList(); // FEAT-SGT-079 (free56): the locator's list stamps
        ReplayChunk(*chosen->ring, chosen->start, chosen->end);
        LostBook::t_list_owner = ~0u;
        LostBook::Checkpoint(sessions.back().primary, u32(pick), chosen->first, chosen->last, false);
        LostBook::LocList(sessions.back().primary, true, u32(pick), chosen->first, chosen->last);
        if (LostBook::list_checks.load(std::memory_order_relaxed)) { // free56: the list's life
            LostBook::ListRun(static_cast<VkCommandBuffer>(*chosen->list),
                              static_cast<VkCommandBuffer>(sessions.back().primary));
        }
        sessions.back().primary.executeCommands(*chosen->list);
        LostBook::LocList(sessions.back().primary, false, u32(pick), chosen->first, chosen->last);
        LostBook::Checkpoint(sessions.back().primary, u32(pick), chosen->first, chosen->last, true);
        if (chosen->seq == m.consumed) {
            ++m.consumed;
            for (auto it = m.ran_ahead.begin(); it != m.ran_ahead.end();) {
                if (*it == m.consumed) {
                    m.ran_ahead.erase(it);
                    ++m.consumed;
                    it = m.ran_ahead.begin();
                } else {
                    ++it;
                }
            }
        } else {
            m.ran_ahead.push_back(chosen->seq);
        }
        if (m.stamps[pick].signal) {
            m.stamps[pick].executed = tail[pick] + 1;
            m.pending_guess.push_back(chosen->guess);
        }
        m.queue[pick].tail.store(tail[pick] + 1, std::memory_order_release);
    }
}

void CommandRing::WaitForSpace(size_t needed) {
#ifndef NDEBUG
    ++full_waits;
#endif
    PublishHeld(); // PERF-SGT-463: the command thread frees space only past what it can see
    // FEAT-SGT-079 (free25b): named in the hang report (a recorder holding `mutex` here waits on the sequencer,
    // which may wait on the other recorder's list, which may wait for `mutex`).
    Native::LockTime::WhereScope where_space{Native::LockTime::AtRingSpace,
                                             Native::LockTime::t_free.m && Native::LockTime::t_free.held ? 1u : 0u};
    static std::atomic<u32> space_logged{0};
    // FEAT-SGT-079 (free4): after 100 ms the renderer's hook runs once (a list with no run open
    // that only another recorder would open; see NativeRenderer::FreeSpaceWait). Null: as before.
    const auto hook = space_wait_hook.load(std::memory_order_relaxed);
    const auto from = hook ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    bool hooked = false;
    while (head_local + needed - tail.load(std::memory_order_acquire) > Capacity) {
        if (hook && !hooked && std::chrono::steady_clock::now() - from >= std::chrono::milliseconds{100}) {
            hooked = true;
            hook();
            if (space_logged.fetch_add(1, std::memory_order_relaxed) < 8) { // FEAT-SGT-079 (free25b)
                LOG_WARNING(Render_Vulkan,
                            "FEAT-SGT-079 free25b: a command ring full for 100 ms ({} bytes asked, {} MB not yet "
                            "replayed){}",
                            needed, (head_local - tail.load(std::memory_order_relaxed)) >> 20,
                            Native::LockTime::t_free.m && Native::LockTime::t_free.held
                                ? ", by a draw holding `mutex` it took on its own"
                                : "");
            }
        }
        std::this_thread::yield();
    }
}

void CommandRing::WaitForWork(u64 seen, const std::stop_token& stoken) {
    // The recorder hands over commands steadily while it works; spin briefly before sleeping.
    // PERF-125: SHADGT_CMD_SPIN pauses (default 2048). The spin was most of this thread's
    // CPU time (replay itself ~23% busy).
    // FIX-419: shadgt7's wait as is (PERF-416/417's adaptive spin and yield wait removed).
    static const u32 spin = [] {
        const char* env = std::getenv("SHADGT_CMD_SPIN");
        return env && *env ? u32(std::strtoul(env, nullptr, 10)) : 2048u;
    }();
    for (u32 i = 0; i < spin; ++i) {
        if (head.load(std::memory_order_acquire) != seen) {
            return;
        }
        _mm_pause();
    }
    const u32 wake_value = wake.load(std::memory_order_acquire);
    sleeping.store(true, std::memory_order_seq_cst);
    if (head.load(std::memory_order_seq_cst) != seen || stoken.stop_requested()) {
        sleeping.store(false, std::memory_order_relaxed);
        return;
    }
    wake.wait(wake_value, std::memory_order_acquire);
}

void Scheduler::SyncCommandThread() {
    if (!ring) {
        return;
    }
    if (before_command_thread_wait) before_command_thread_wait(); // FEAT-SGT-079
    ring->PublishHeldHere(); // PERF-SGT-463
    const u64 target = ring->Recorded();
    if (ring->Replayed() >= target) {
        return;
    }
#ifndef NDEBUG
    const auto start = std::chrono::steady_clock::now();
#endif
    u32 spins = 0;
    while (ring->Replayed() < target) {
        if (++spins < 512) {
            _mm_pause();
        } else {
            std::this_thread::yield();
        }
    }
#ifndef NDEBUG
    sync_waits.fetch_add(1, std::memory_order_relaxed);
    sync_wait_ns.fetch_add(u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now() - start)
                                   .count()),
                           std::memory_order_relaxed);
#endif

}

void Scheduler::WaitSubmitted(u64 tick) {
    if (!ring) {
        return;
    }
    ring->PublishHeldHere(); // PERF-SGT-463
    u64 submitted = submitted_tick.load(std::memory_order_acquire);
    Native::LockTime::WhereScope where{Native::LockTime::AtTickWait, u32(tick)}; // FEAT-SGT-079 (free19)
    while (submitted < tick) {
        submitted_tick.wait(submitted, std::memory_order_acquire);
        submitted = submitted_tick.load(std::memory_order_acquire);
    }
}

vk::CommandBuffer Scheduler::DirectCommandBuffer() {
    // The caller records into the primary itself: the command thread, idle meanwhile, must not cut it.
    if (ring) ring->RecordControl([](Scheduler& scheduler) { scheduler.primary_clean = false; });
    SyncCommandThread();
    return sessions.back().primary;
}

void Scheduler::CommandThread(std::stop_token stoken) {
    SCOPE_EXIT { Common::UpdateCoreOwner(2, false); };
    Common::SetCurrentThreadName("shadGT:VkCommands");
    Common::PreferPerformanceCores(); // PERF-088
    Common::ClaimRendererCore(Common::RendererCore::VulkanCommands); // PERF-SGT-301
    t_command_thread = true; // FEAT-SGT-079 (S4)
    u64 stranded_at = 0;
    auto& commands = *ring;
    u64 position = commands.Replayed();
#ifndef NDEBUG
    u64 window_commands = 0;
    u64 window_busy_ns = 0;
    auto window_start = std::chrono::steady_clock::now();
#endif
    while (!stoken.stop_requested()) {
        const u64 end = commands.Published();
        if (position == end) {
            commands.SetReplayed(position);
#ifndef NDEBUG
            const auto now = std::chrono::steady_clock::now();
            if (Common::DiagnosticsBuilt && now - window_start >= std::chrono::seconds{2}) {
                const double seconds = std::chrono::duration<double>(now - window_start).count();
                LOG_WARNING(Render_Vulkan,
                            "PERF-084 command thread in {:.1f} s: {} commands, busy {:.0f}%; "
                            "recorder waited {} times for ring space, {} times for the thread "
                            "({:.1f} ms)",
                            seconds, window_commands, window_busy_ns / (seconds * 1e7),
                            commands.full_waits, sync_waits.exchange(0),
                            sync_wait_ns.exchange(0) / 1e6);
                commands.full_waits = 0;
                window_commands = 0;
                window_busy_ns = 0;
                window_start = now;
            }
#endif
            if (MergeFollow* m = follow_requests; m && m->ct_feeds && m->unfed_commands != 0 &&
                                                  m->unfed_oldest_ns != stranded_at && SubmittedWorkDone()) {
                // FEAT-SGT-079 (S4): out of commands with run lists unsubmitted and the GPU idle
                // (once per such stretch of lists).
                stranded_at = m->unfed_oldest_ns;
                m->stranded.fetch_add(1, std::memory_order_relaxed);
            }
            if (MergeFollow* m = follow_requests; m && m->seq_feeds && m->ct_feeds && primary_clean) {
                FeedWhileIdle(*m, commands, position, stoken);
                if (commands.Published() != position) continue;
            }
            {
                Native::LockTime::SeqScope idle_time{Native::LockTime::SeqIdle}; // FEAT-SGT-079 (LOCKTIME)
                commands.WaitForWork(position, stoken);
            }
            continue;
        }
        Common::UpdateCoreOwner(2, true); // PERF-GT7-048
#ifndef NDEBUG
        const auto start = std::chrono::steady_clock::now();
#endif
        u32 since_progress = 0;
        Native::LockTime::SeqScope busy_time{Native::LockTime::SeqBusy}; // FEAT-SGT-079 (LOCKTIME)
        while (position != end) {
            auto* header = commands.At(position);
            if (header->exec != nullptr) {
                if (Native::LockTime::WhereOn()) { // FEAT-SGT-079 (free20): the hang report
                    Native::LockTime::g_seq_now.exec.store(reinterpret_cast<const void*>(header->exec),
                                                           std::memory_order_relaxed);
                }
                header->exec(*this, reinterpret_cast<u8*>(header) + header->fn_offset);
#ifndef NDEBUG
                ++window_commands;
#endif
            }
            position += header->size;
            if (++since_progress == 64) {
                commands.SetReplayed(position);
                since_progress = 0;
            }
        }
        commands.SetReplayed(position);
#ifndef NDEBUG
        window_busy_ns += u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now() - start)
                                  .count());
#endif

    }
}

void Scheduler::BeginRendering(const RenderState& new_state) {
    if (is_rendering && render_state == new_state) {
        return;
    }
    EndRendering();
    is_rendering = true;
    render_state = new_state;

    std::array<vk::RenderingAttachmentInfo, 8> color_attachments;
    for (u32 i = 0; i < render_state.num_color_attachments; ++i) {
        const auto& cb = render_state.color_attachments[i];
        color_attachments[i] = vk::RenderingAttachmentInfo{
            .imageView = cb.image_view,
            .imageLayout = cb.image_layout,
            .loadOp = cb.is_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
            .storeOp = vk::AttachmentStoreOp::eStore,
            .clearValue = vk::ClearValue{.color = vk::ClearColorValue{.uint32 = cb.clear_value}},
        };
    }

    const auto& db = render_state.depth_stencil_attachment;
    const vk::RenderingAttachmentInfo depth_attachment = {
        .imageView = db.image_view,
        .imageLayout = db.image_layout,
        .loadOp = db.depth_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
        .storeOp = vk::AttachmentStoreOp::eStore,
        .clearValue =
            vk::ClearValue{.depthStencil = vk::ClearDepthStencilValue{.depth = std::bit_cast<float>(
                                                                          db.clear_value[0])}},
    };
    const vk::RenderingAttachmentInfo stencil_attachment = {
        .imageView = db.image_view,
        .imageLayout = db.image_layout,
        .loadOp = db.stencil_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
        .storeOp = vk::AttachmentStoreOp::eStore,
        .clearValue = vk::ClearValue{.depthStencil =
                                         vk::ClearDepthStencilValue{.stencil = db.clear_value[1]}},
    };

    const vk::RenderingInfo rendering_info = {
        .renderArea =
            {
                .offset = {0, 0},
                .extent = {render_state.width, render_state.height},
            },
        .layerCount = render_state.num_layers,
        .colorAttachmentCount = render_state.num_color_attachments,
        .pColorAttachments = color_attachments.data(),
        .pDepthAttachment = db.has_depth ? &depth_attachment : nullptr,
        .pStencilAttachment = db.has_stencil ? &stencil_attachment : nullptr,
    };

    CommandBuffer().beginRendering(rendering_info);
}

void Scheduler::EndRendering() {
    if (!is_rendering) {
        return;
    }
    is_rendering = false;
    CommandBuffer().endRendering();
}

CmdBuf Scheduler::UploadCommandBuffer() {
    if (ring) {
        if (CommandRing* worker = ThreadRing()) {
            return CmdBuf{worker, CmdTarget::Upload}; // MT-002
        }
        return CmdBuf{ring.get(), CmdTarget::Upload};
    }
    return CmdBuf{OpenUploadCommandBuffer()};
}

vk::CommandBuffer Scheduler::OpenUploadCommandBuffer() {
    auto& upload_cmdbuf = sessions.back().upload;
    if (upload_cmdbuf) {
        return upload_cmdbuf;
    }
    const vk::CommandBufferBeginInfo begin_info = {
        .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit,
    };
    upload_cmdbuf = command_pool.Commit();
    Check(upload_cmdbuf.begin(begin_info));
    // PERF-066: the uploads come after all work recorded before this session.
    const vk::MemoryBarrier2 before{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
        .dstAccessMask = vk::AccessFlagBits2::eTransferWrite | vk::AccessFlagBits2::eTransferRead,
    };
    upload_cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &before,
    });
    return upload_cmdbuf;
}

#ifndef NDEBUG
// DIAG-118: where submits come from, every 2 s.
static void NoteFlush(const std::source_location& loc) {
    static std::mutex diag_mutex;
    static std::map<std::pair<std::string_view, u32>, u64> sites;
    static auto since = std::chrono::steady_clock::now();
    std::scoped_lock lk{diag_mutex};
    std::string_view file = loc.file_name();
    if (const auto slash = file.find_last_of("/\\"); slash != std::string_view::npos) {
        file.remove_prefix(slash + 1);
    }
    ++sites[{file, loc.line()}];
    const auto now = std::chrono::steady_clock::now();
    if (now - since >= std::chrono::seconds{2}) {
        std::string text;
        for (const auto& [site, count] : sites) {
            text += fmt::format(" {}:{}={}", site.first, site.second, count);
        }
        LOG_WARNING(Render_Vulkan, "DIAG-118: submits in 2 s by caller:{}", text);
        sites.clear();
        since = now;
    }
}

#endif
u64 Scheduler::Flush(SubmitInfo& info, std::source_location loc) {
#ifndef NDEBUG
    NoteFlush(loc);
#endif
    // When flushing, we only send data to the driver; no waiting is necessary.
    return SubmitExecution(info);
}

void Scheduler::Flush(std::source_location loc) {
    SubmitInfo info{};
    Flush(info, loc);
}

void Scheduler::Finish(std::source_location loc) {
    // When finishing, we need to wait for the submission to have executed on the device.
    const u64 presubmit_tick = CurrentTick();
    SubmitInfo info{};
    t_submit_cause = 3; // FEAT-SGT-079 (S4, count)
    SubmitExecution(info);
    t_submit_cause = 0;
    Wait(presubmit_tick, loc);
}

void Scheduler::Wait(u64 tick, std::source_location loc) {
    if (tick >= work_semaphore.CurrentTick()) {
        // Make sure we are not waiting for the current tick without signalling
        SubmitInfo info{};
        t_submit_cause = 4; // FEAT-SGT-079 (S4, count)
        Flush(info);
        t_submit_cause = 0;
    }
    if (work_semaphore.IsFree(tick)) {
        return;
    }
    Common::Nvtx::Scope nvtx{"wait for GPU"}; // DIAG-056
    AmdGpu::RecorderParts::Scope part{AmdGpu::RecorderParts::Part::GpuWaits}; // DIAG-GT7-005
#ifndef NDEBUG
    const auto start = std::chrono::steady_clock::now();
#endif
    work_semaphore.Wait(tick);
#ifndef NDEBUG
    RecordGpuWait(loc, std::chrono::steady_clock::now() - start);
#endif
}

void Scheduler::PopPendingOperations() {
    // PERF-045: called before every draw; reading the timeline semaphore is a driver call, so
    // only when an operation waits for the GPU. Submits and Scheduler::IsFree refresh it too.
    // -DisablePerf 57 reads it every time.
    static const bool skip_idle_refresh = Common::PerfFeatureEnabled(57);
    // PERF-SGT-469
    if (skip_idle_refresh && !has_pending_ops.load(std::memory_order_acquire)) {
        return;
    }
    std::unique_lock lk(pending_ops_mutex);
    if (skip_idle_refresh && pending_ops.empty()) {
        return;
    }
    work_semaphore.Refresh();
    while (!pending_ops.empty() && work_semaphore.IsFree(pending_ops.front().gpu_tick)) {
        pending_ops.front().callback();
        pending_ops.pop();
    }
    if (pending_ops.empty()) {
        has_pending_ops.store(false, std::memory_order_release);
    }
}

void Scheduler::BeginSession() {
    EndSession();

    session_open = true;
    ++session_id;
    if (ring) {
        ring->RecordControl([](Scheduler& scheduler) { scheduler.OpenSession(); });
    } else {
        OpenSession();
    }

    // Invalidate dynamic state so it gets applied to the new command buffer.
    dynamic_state.Invalidate();

#if TRACY_GPU_ENABLED
    auto* profiler_ctx = instance.GetProfilerContext();
    if (profiler_ctx) {
        static const auto scope_loc =
            GPU_SCOPE_LOCATION("Guest Frame", MarkersPalette::GpuMarkerColor);
        new (profiler_scope) tracy::VkCtxScope{profiler_ctx, &scope_loc, current_cmdbuf, true};
    }
#endif
}

void Scheduler::OpenSession() {
    auto& session = sessions.emplace_back();
    const vk::CommandBufferBeginInfo begin_info = {
        .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit,
    };
    session.primary = command_pool.Commit();
    Check(session.primary.begin(begin_info));
    primary_clean = true;
}

void Scheduler::EndSession() {
    if (!session_open) {
        return;
    }

    if (on_session) {
        on_session();
    }

    EndRendering();
    session_open = false;
    if (ring) {
        ring->RecordControl([](Scheduler& scheduler) { scheduler.CloseSession(); });
    } else {
        CloseSession();
    }
}

void Scheduler::CloseSession() {
    primary_clean = false; // ended here; its submit and the next session are commands of their own
    const auto& session = sessions.back();
    if (session.upload) {
        // PERF-066: the session's work sees the uploads.
        const vk::MemoryBarrier2 after{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
        };
        session.upload.pipelineBarrier2(vk::DependencyInfo{
            .memoryBarrierCount = 1,
            .pMemoryBarriers = &after,
        });
        Check(session.upload.end());
    }
    Check(session.primary.end());
}

u64 Scheduler::SubmitExecution(SubmitInfo& info) {
    Common::PhaseTimer submit_timer{Common::Phase::Submit};
    RYDIAG_SCOPE(Submit);
    AmdGpu::RecorderParts::Scope part{AmdGpu::RecorderParts::Part::Submits}; // DIAG-GT7-005
    // PERF-084: the queue lock is taken only around queue calls (the submit callback's sparse
    // binds take it themselves), so the command thread can submit while the recorder works.
    if (submit_watch) [[unlikely]] {
        submit_watch(); // FEAT-SGT-079 (count only)
    }
    MergeFollow* const feeds = follow_requests && follow_requests->ct_feeds ? follow_requests : nullptr;
    if (feeds) [[unlikely]] {
        // FEAT-SGT-079 (S4, checks and counts): work ticks are handed out by submitting threads
        // only, one at a time; the command thread's feeds hand out none.
        if (t_command_thread) feeds->ct_ticks.fetch_add(1, std::memory_order_relaxed);
        if (submitting.fetch_add(1, std::memory_order_acq_rel) != 0) {
            feeds->two_threads.fetch_add(1, std::memory_order_relaxed);
        }
        const u32 cause = t_submit_cause != 0 ? t_submit_cause
                          : info.num_wait_semas != 0 || info.num_signal_semas != 0 || info.fence ? 2
                                                                                                  : 1;
        feeds->submits[cause].fetch_add(1, std::memory_order_relaxed);
    }
    SCOPE_EXIT {
        if (feeds) submitting.fetch_sub(1, std::memory_order_acq_rel);
    };
    const u64 signal_value = work_semaphore.NextTick();
    const ScopedSubmitSignal submit_signal_scope{signal_value};

#if TRACY_GPU_ENABLED
    auto* profiler_ctx = instance.GetProfilerContext();
    if (profiler_ctx) {
        profiler_scope->~VkCtxScope();
        TracyVkCollect(profiler_ctx, current_cmdbuf);
    }
#endif

    if (instance.IsIntel()) {
        EndSession(); // FIX-188: Intel Arc (#65)
    }

#ifndef NDEBUG
    const auto callback_start = std::chrono::steady_clock::now();
#endif
    if (on_submit) {
        on_submit(info);
    }

#ifndef NDEBUG
    const auto callback_end = std::chrono::steady_clock::now();
#endif
    if (!instance.IsIntel()) {
        EndSession();
    }

#ifndef NDEBUG
    const auto session_end = std::chrono::steady_clock::now();
#endif
    info.AddSignal(work_semaphore.Handle(), signal_value);
    MergeFollow* const s5 = follow_requests && follow_requests->s5_on ? follow_requests : nullptr;
    if (s5 && ring) [[unlikely]] {
        // FEAT-SGT-079 (S5, check): the CPU may read after this submit (a fence or label one
        // surely; held fences ride any): every write-back copy recorded so far (the caller's
        // list is spliced above) must have been met by now.
        std::array<u64, MergeFollow::Owners> written{};
        for (u32 o = 0; o < s5->owners; ++o) { // free52: the owners there are
            written[o] = s5->s5_wb_written[o].load(std::memory_order_acquire);
        }
        const bool fenced = t_cpu_read_submit;
        ring->RecordControl([info, signal_value, s5, written, fenced](Scheduler& scheduler) mutable {
            s5->CheckCpuRead(written, fenced);
            scheduler.SubmitSessions(info, signal_value);
        });
    } else if (ring) {
        ring->RecordControl([info, signal_value](Scheduler& scheduler) mutable {
            scheduler.SubmitSessions(info, signal_value);
        });
    } else {
        SubmitSessions(info, signal_value);
    }

#ifndef NDEBUG
    const auto queue_end = std::chrono::steady_clock::now();
#endif
    BeginSession();

    // Apply pending operations
#ifndef NDEBUG
    const auto begin_end = std::chrono::steady_clock::now();
#endif
    PopPendingOperations();
#ifndef NDEBUG
    const auto finish = std::chrono::steady_clock::now();
    const auto ms = [](auto end, auto begin) {
        return std::chrono::duration<double, std::milli>(end - begin).count();
    };
    if (ms(finish, callback_start) >= 4.0) {
        LOG_WARNING(Render_Vulkan,
                    "NAT: slow submit callback {:.2f} ms, end {:.2f}, enqueue/submit {:.2f}, begin {:.2f}, pending {:.2f}",
                    ms(callback_end, callback_start), ms(session_end, callback_end),
                    ms(queue_end, session_end), ms(begin_end, queue_end), ms(finish, begin_end));
    }
#endif
    return signal_value;
}

void Scheduler::SubmitSessions(SubmitInfo& info, u64 signal_value) {
    if (follow_stamps) { // FEAT-SGT-079: the lists run since the last submit go with this one
        follow_stamps->Stamp(signal_value);
    }
    if (follow_requests) { // FEAT-SGT-079 (S2): the ticks their publishers allotted, against this one
        follow_requests->ResolveTicks(signal_value);
    }
    if (follow_stamps && follow_stamps->on_stamp) {
        // FEAT-SGT-079 (S3): what waited for these lists' submit (list-marked retires), timed.
        const auto from = std::chrono::steady_clock::now();
        follow_stamps->on_stamp();
        follow_stamps->ct_stamp_ns.fetch_add(
            u64(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - from)
                    .count()),
            std::memory_order_relaxed);
    }
    if (MergeFollow* m = follow_requests; m && m->ct_feeds) {
        // FEAT-SGT-079 (S4): this submit's work ticks also mean the splits before it are done.
        if (feed_wait_due) {
            if (info.num_wait_semas < info.wait_semas.size()) {
                info.AddWait(feed_semaphore->Handle(), feed_last.load(std::memory_order_relaxed));
            } else {
                m->split_wait_full.fetch_add(1, std::memory_order_relaxed);
            }
            feed_wait_due = false;
        }
        NoteFed(*m, NowNs());
    }
    MergeFollow* const feeds = follow_requests && follow_requests->ct_feeds ? follow_requests : nullptr;
    if (feeds && feeds->labels) TakeLabels(*feeds, 0, signal_value);
    QueueSessions(info, true, signal_value);
    if (feeds) NoteCarried(*feeds, signal_value, false); // before its tick reads as submitted (WaitCarried)
    work_semaphore.Refresh();
    if (ring) {
        submitted_tick.store(signal_value, std::memory_order_release);
        submitted_tick.notify_all();
        submits_made.fetch_add(1, std::memory_order_release); // see WaitCarried
        submits_made.notify_all();
    }
}

// FEAT-SGT-079 (free53): this thread's id as the OS shows it (std::thread::id prints it), read once per thread.
static u32 SubmitThreadId() {
    static thread_local const u32 id = [] {
        std::ostringstream os;
        os << std::this_thread::get_id();
        return u32(std::strtoul(os.str().c_str(), nullptr, 10));
    }();
    return id;
}

// FEAT-SGT-079 (free53, SHADGT_SUBMIT_RESCUE=1, opt-in, off by default): a submit the driver refused queues nothing,
// so its semaphore signals never come and every later batch waiting on them holds the queue. With the switch on, a
// refused submit is tried again (up to 3 times, 1 ms apart) and, still refused, its timeline signals are set from the
// host: its work is lost (counted and logged) but the queue goes on.
static bool SubmitRescueOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_SUBMIT_RESCUE");
        return env && env[0] == '1';
    }();
    return on;
}

void Scheduler::QueueSessions(SubmitInfo& info, bool texture_manager, u64 work_tick) {
    boost::container::small_vector<vk::CommandBuffer, 4> cmd_buffers;
    for (const auto& session : sessions) {
        if (session.upload) {
            cmd_buffers.push_back(session.upload);
        }
        cmd_buffers.push_back(session.primary);
    }
    sessions.clear();

    // A ready frame is sampled by the fragment shader, before color attachment output.
    // Include every supported wait semaphore and protect uploads and other shader accesses too.
    std::array<vk::PipelineStageFlags, std::tuple_size_v<decltype(info.wait_semas)>>
        wait_stage_masks;
    wait_stage_masks.fill(vk::PipelineStageFlagBits::eAllCommands);

    const vk::TimelineSemaphoreSubmitInfo timeline_si = {
        .waitSemaphoreValueCount = info.num_wait_semas,
        .pWaitSemaphoreValues = info.wait_ticks.data(),
        .signalSemaphoreValueCount = info.num_signal_semas,
        .pSignalSemaphoreValues = info.signal_ticks.data(),
    };

    const vk::SubmitInfo submit_info = {
        .pNext = &timeline_si,
        .waitSemaphoreCount = info.num_wait_semas,
        .pWaitSemaphores = info.wait_semas.data(),
        .pWaitDstStageMask = wait_stage_masks.data(),
        .commandBufferCount = static_cast<u32>(cmd_buffers.size()),
        .pCommandBuffers = cmd_buffers.data(),
        .signalSemaphoreCount = info.num_signal_semas,
        .pSignalSemaphores = info.signal_semas.data(),
    };

    const u64 submit_job_hi = LostBook::current.job_hi; // FEAT-SGT-079 (free20): before the seal clears it
    u64 serial = 0; // FEAT-SGT-079 (free53): the book's number for this submit, for NoteQueued
    if (LostBook::on.load(std::memory_order_relaxed)) {
        // FEAT-SGT-079 (free15): what this submit carries, sealed before it is made.
        u64 tick = 0;
        for (u32 i = 0; i < info.num_signal_semas; ++i) tick = std::max(tick, info.signal_ticks[i]);
        const u64 hi = LostBook::current.job_hi;
        if (LostBook::StallBookRequested()) { // FEAT-SGT-079 (free35): its semaphores, for the stall book
            LostBook::NameSemaphore(reinterpret_cast<u64>(static_cast<VkSemaphore>(work_semaphore.Handle())),
                                    "work timeline");
            std::array<u64, 4> ws{}, ss{};
            for (u32 i = 0; i < info.num_wait_semas && i < 4; ++i) {
                ws[i] = reinterpret_cast<u64>(static_cast<VkSemaphore>(info.wait_semas[i]));
            }
            for (u32 i = 0; i < info.num_signal_semas && i < 4; ++i) {
                ss[i] = reinterpret_cast<u64>(static_cast<VkSemaphore>(info.signal_semas[i]));
            }
            LostBook::NoteSemaphores(info.num_wait_semas, ws.data(), info.wait_ticks.data(), info.num_signal_semas,
                                     ss.data(), info.signal_ticks.data());
        }
        serial = LostBook::Seal(tick, work_semaphore.KnownGpuTick(), hi ? Native::LockTime::FreeLevelOf(hi) : 0,
                                !texture_manager);
    }
    {
        // FEAT-SGT-079 (free20): the hang report's word for the submit (the highest job it carries, when known).
        Native::LockTime::WhereScope where_submit{Native::LockTime::AtSubmit, u32(submit_job_hi & 0xffffff)};
        const u64 call_from = serial != 0 ? NowNs() : 0;
        std::scoped_lock lk{submit_mutex};
        // FIX-SGT-481: before the calls, so that one which never returns counts as a stuck GPU.
        if (work_tick != 0) work_semaphore.NoteSubmitted(work_tick);
        if (serial != 0) { // FEAT-SGT-079 (free53): who holds the lock, for the stall book
            LostBook::submit_holder_since_ns.store(NowNs(), std::memory_order_relaxed);
            LostBook::submit_holder.store(SubmitThreadId(), std::memory_order_release);
        }
        if (texture_manager) ImGui::Core::TextureManager::Submit();
        auto submit_result = instance.GetGraphicsQueue().submit(submit_info, info.fence);
        if (submit_result == vk::Result::eErrorDeviceLost) {
            instance.LogDeviceFault(); // DIAG-206
        }
        ASSERT_MSG(submit_result != vk::Result::eErrorDeviceLost, "Device lost during submit");
        if (submit_result != vk::Result::eSuccess) [[unlikely]] {
            // FEAT-SGT-079 (free53): before, only a lost device was looked at: any other refusal queued nothing and
            // its signals never came, silently. Always logged (the first 16), and counted.
            static std::atomic<u32> refused{0};
            const u32 n = refused.fetch_add(1, std::memory_order_relaxed);
            if (n < 16) {
                LOG_ERROR(Render_Vulkan,
                          "FEAT-SGT-079 free53: vkQueueSubmit refused ({}) for a {} submit (signals {}: first to {}), "
                          "{} command buffers, on {}: nothing of it is queued{}",
                          vk::to_string(submit_result), texture_manager ? "real" : "split", info.num_signal_semas,
                          info.num_signal_semas ? info.signal_ticks[0] : 0, cmd_buffers.size(),
                          Common::GetCurrentThreadName(),
                          SubmitRescueOn() ? "; SHADGT_SUBMIT_RESCUE=1: tried again" : "");
            }
            for (u32 attempt = 0; SubmitRescueOn() && attempt < 3 && submit_result != vk::Result::eSuccess &&
                                  submit_result != vk::Result::eErrorDeviceLost;
                 ++attempt) {
                std::this_thread::sleep_for(std::chrono::milliseconds{1});
                submit_result = instance.GetGraphicsQueue().submit(submit_info, info.fence);
            }
            if (SubmitRescueOn() && submit_result != vk::Result::eSuccess &&
                submit_result != vk::Result::eErrorDeviceLost) {
                // Still refused: the timeline signals set from the host, so later batches waiting on them go on.
                for (u32 i = 0; i < info.num_signal_semas; ++i) {
                    const vk::SemaphoreSignalInfo signal{.semaphore = info.signal_semas[i], .value = info.signal_ticks[i]};
                    static_cast<void>(instance.GetDevice().signalSemaphore(signal));
                }
                LOG_ERROR(Render_Vulkan, "FEAT-SGT-079 free53: the submit stayed refused ({}); its {} signals were set "
                                         "from the host and its work is lost",
                          vk::to_string(submit_result), info.num_signal_semas);
            } else if (SubmitRescueOn() && submit_result == vk::Result::eSuccess) {
                LOG_ERROR(Render_Vulkan, "FEAT-SGT-079 free53: the refused submit was queued on a later try");
            }
        }
        if (serial != 0) {
            LostBook::submit_holder.store(0, std::memory_order_release);
            LostBook::NoteQueued(serial, s32(submit_result), SubmitThreadId(), NowNs() - call_from);
        }
    }
}

void Scheduler::EnableCommandThreadFeeds(MergeFollow& m, const std::atomic<bool>* queued,
                                         const std::atomic<u64>* value, vk::Semaphore semaphore) {
    // FEAT-SGT-079 (S4): before the first run (the recorder that records the main ring).
    if (!feed_semaphore) feed_semaphore = std::make_unique<Semaphore>(instance);
    // FEAT-SGT-079 (free35): named for the stall book (SHADGT_STALL_BOOK=1)
    LostBook::NameSemaphore(reinterpret_cast<u64>(static_cast<VkSemaphore>(feed_semaphore->Handle())), "feed");
    LostBook::NameSemaphore(reinterpret_cast<u64>(static_cast<VkSemaphore>(semaphore)), "arena (sparse binds)");
    arena_queued = queued;
    arena_value = value;
    arena_semaphore = semaphore;
    m.ct_feeds = true;
}

bool Scheduler::SubmittedWorkDone() {
    // FEAT-SGT-079 (S4): what the command thread submitted, not the ticks handed out (those of
    // submits still in the ring are not submitted, so never done: the recorder's old rule read
    // those). A real submit waits for the splits before it, so its tick covers them.
    const u64 real = submitted_tick.load(std::memory_order_acquire);
    if (real != 0 && !IsFree(real)) {
        return false;
    }
    const u64 fed = feed_last.load(std::memory_order_acquire);
    if (fed == 0 || !feed_semaphore || feed_semaphore->IsFree(fed)) {
        return true;
    }
    feed_semaphore->Refresh();
    return feed_semaphore->IsFree(fed);
}

void Scheduler::NoteFed(MergeFollow& m, u64 now_ns) {
    // FEAT-SGT-079 (S4): a submit on this thread carries every list run so far.
    if (m.unfed_oldest_ns != 0) {
        const u64 waited = now_ns > m.unfed_oldest_ns ? now_ns - m.unfed_oldest_ns : 0;
        if (waited > m.unfed_max_ns.load(std::memory_order_relaxed)) {
            m.unfed_max_ns.store(waited, std::memory_order_relaxed); // this thread only
        }
        if (m.prev_interval_ns != 0 && waited > m.prev_interval_ns) {
            m.unfed_long.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (m.last_submit_ns != 0) m.prev_interval_ns = now_ns - m.last_submit_ns;
    m.last_submit_ns = now_ns;
    m.unfed_commands = 0;
    m.unfed_oldest_ns = 0;
}

void Scheduler::NoteCarried(MergeFollow& m, u64 value, bool split) {
    const u64 number = carried_count.load(std::memory_order_relaxed) + 1;
    Carried& c = carried[number % carried.size()];
    c.rides.store(m.labels_through.load(std::memory_order_relaxed), std::memory_order_release);
    c.value.store(value, std::memory_order_release);
    c.split.store(split, std::memory_order_release);
    for (u32 o = 0; o < MergeFollow::Owners; ++o) {
        c.lists[o].store(m.stamps[o].executed, std::memory_order_release);
    }
    carried_count.store(number, std::memory_order_release);
    m.labels_ready = false;
    sent_before = last_sent;
    last_sent = {value, split};
}

bool Scheduler::SplitSubmit(MergeFollow& m) {
    // FEAT-SGT-079 (S4, the command thread, between lists in a run): the primary so far goes to
    // the queue now, as one more batch in submission order, with no work tick: every tick and
    // list stamp stays with the real submits, the next of which waits for this one. The
    // stream of commands is cut, not reordered: barriers recorded later still order against
    // this work (submission order), barriers not recorded yet stay with the recorder that
    // holds them, and the upload buffer of the next session runs after this one.
    // Arena pages bound only at the recorder's next submit may be used by what is cut here:
    // not while any is queued; else after the last bind.
    if (arena_queued && arena_queued->load(std::memory_order_acquire)) {
        m.refused_binds.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const u64 from = NowNs();
    SubmitInfo info{};
    if (arena_value) {
        if (const u64 bound = arena_value->load(std::memory_order_acquire); bound != 0) {
            info.AddWait(arena_semaphore, bound);
        }
    }
    const u64 value = feed_last.load(std::memory_order_relaxed) + 1;
    info.AddSignal(feed_semaphore->Handle(), value);
    CloseSession();
    QueueSessions(info, false); // and forgets them
    OpenSession();
    m.splits_made.fetch_add(1, std::memory_order_relaxed);
    if (m.labels_ready) m.label_splits.fetch_add(1, std::memory_order_relaxed);
    feed_last.store(value, std::memory_order_release);
    NoteCarried(m, value, true);
    submits_made.fetch_add(1, std::memory_order_release);
    submits_made.notify_all();
    feed_wait_due = true;
    m.feeds_made.fetch_add(1, std::memory_order_relaxed);
    m.submits[0].fetch_add(1, std::memory_order_relaxed);
    const u64 now = NowNs();
    NoteFed(m, now);
    m.ct_feed_ns.fetch_add(now - from, std::memory_order_relaxed);
    m.split_ns.fetch_add(now - from, std::memory_order_relaxed);
    return true;
}

#ifndef NDEBUG
void Scheduler::PerfMonitorThread(std::stop_token stoken) {
    // PERF-DIAG-007: every 2 s, how busy the GPU was (sampled: submitted work not yet complete)
    // and which threads used the CPU, to tell GPU-bound, CPU-bound and serialized frames apart.
    Common::SetCurrentThreadName("shadGT:PerfMonitor");
    // PERF-GT7-054: the thread sampling (a Toolhelp snapshot of every thread on the system,
    // twice) ran 61 ms in a 65 ms frame at normal priority, every 2 s, in play too: 6 of 70
    // pre-race spikes in two runs. Low priority, so the game's and the renderer's threads come
    // first, and the snapshots every 10 s.
    Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
    if (Common::DiagnosticsBuilt) {
        Common::SampleThreadCpuUsage(0);
    }
    u32 windows = 0;
    auto window_start = std::chrono::steady_clock::now();
    u64 samples = 0;
    u64 busy_samples = 0;
    u64 window_tick = CurrentTick();
    while (!stoken.stop_requested()) {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
        work_semaphore.Refresh();
        const u64 submitted = work_semaphore.CurrentTick() - 1;
        ++samples;
        busy_samples += work_semaphore.KnownGpuTick() < submitted ? 1 : 0;
        const auto now = std::chrono::steady_clock::now();
        if (now - window_start < std::chrono::seconds{2}) {
            continue;
        }
        const u64 tick = work_semaphore.CurrentTick();
        const bool sample_threads = ++windows % 5 == 0; // PERF-GT7-054: every 10 s
        if (sample_threads) {
            Common::ConfineDriverCompileThreads(); // PERF-GT7-024
        }
        // The reports, not the thread: it also confines the driver's compile threads and
        // watches for a stuck GPU (DIAG-103) in every build.
        if (Common::DiagnosticsBuilt) {
            LOG_WARNING(Render_Vulkan,
                        "Perf monitor {:.1f} s: GPU busy {:.0f}%, {} submits; CPU {}",
                        std::chrono::duration<double>(now - window_start).count(),
                        samples ? busy_samples * 100.0 / samples : 0.0, tick - window_tick,
                        sample_threads ? Common::SampleThreadCpuUsage(10)
                                       : std::string{"(threads sampled every 10 s)"});
            LOG_WARNING(Render_Vulkan, "Frontend work in {:.1f} s: {}",
                        std::chrono::duration<double>(now - window_start).count(),
                        Common::TakeWorkCounters());
        }
        // DIAG-103: the GPU busy with nothing new submitted for 10 s: the GPU (or a wait on it) is
        // stuck; once per run, every thread's stack goes to user\log\gpu-stuck-stacks.txt.
        static u32 stuck_windows = 0;
        static bool dumped = false;
        stuck_windows = (samples && busy_samples == samples && tick == window_tick)
                            ? stuck_windows + 1
                            : 0;
        if (stuck_windows >= 5 && !dumped) {
            dumped = true;
            LOG_WARNING(Render_Vulkan, "DIAG-103: GPU work unfinished for 10 s with nothing new "
                        "submitted (GPU tick {} of {})", work_semaphore.KnownGpuTick(),
                        tick - 1);
            DumpThreadStacks(L"gpu-stuck-stacks.txt");
        }
        window_start = now;
        window_tick = tick;
        samples = 0;
        busy_samples = 0;
    }
}

#endif
Scheduler::CarriedBy Scheduler::WaitCarried(const PendingOp& op, const std::stop_token& stoken) {
    using Clock = std::chrono::steady_clock;
    const auto has = [&](const Carried& c) {
        return op.ride != 0 ? c.rides.load(std::memory_order_acquire) >= op.ride
                            : c.lists[op.owner].load(std::memory_order_acquire) >= op.list;
    };
    Clock::time_point late{}, asked{};
    for (;;) {
        // Before what it announces is read, the stop too (its callback moves it).
        const u64 made = submits_made.load(std::memory_order_acquire);
        if (stoken.stop_requested()) return CarriedBy::None;
        const u64 last = carried_count.load(std::memory_order_acquire);
        // The books hold the last 64: far behind, a later submit is asked (it carried no less).
        if (last >= next_carried + carried.size() / 2) next_carried = last - carried.size() / 2 + 1;
        u64 at = next_carried; // (kept only where found: the next operation may have gone with one passed here)
        while (at <= last && !has(carried[at % carried.size()])) ++at;
        if (at <= last) {
            const Carried& c = carried[at % carried.size()];
            const u64 value = c.value.load(std::memory_order_acquire);
            const bool split = c.split.load(std::memory_order_acquire);
            if (carried_count.load(std::memory_order_acquire) - at >= carried.size() - 1) {
                continue; // written over while it was read
            }
            next_carried = at;
            (split ? *feed_semaphore : work_semaphore).Wait(value);
            return split ? CarriedBy::Split : CarriedBy::Submit;
        }
        if (submitted_tick.load(std::memory_order_acquire) < op.gpu_tick) {
            late = {};
            submits_made.wait(made, std::memory_order_acquire);
            continue;
        }
        if (submits_made.load(std::memory_order_acquire) != made) continue; // made meanwhile
        // The submit it was held for went without it: some earlier job of another owner was not recorded or
        // not run yet. That job's list brings the next feed, or the command thread sees its mark move
        // (FeedWhileIdle); where it may not cut the primary a run is asked for, after which it may. By the
        // tick after 100 ms, counted: a label must come.
        const auto now = Clock::now();
        if (late == Clock::time_point{}) late = asked = now;
        MergeFollow* const m = follow_requests;
        if (now - late > std::chrono::milliseconds{100}) {
            if (m) m->rides_late.fetch_add(1, std::memory_order_relaxed);
            if (m && op.ride != 0) m->labels_given_up.store(op.ride, std::memory_order_release);
            return CarriedBy::None;
        }
        if (m && m->ask_run && now - asked >= std::chrono::milliseconds{1}) {
            asked = now;
            m->ask_run();
        }
        std::this_thread::sleep_for(std::chrono::microseconds{50});
    }
}

void Scheduler::PriorityPendingOpsThread(std::stop_token stoken) {
    Common::SetCurrentThreadName("shadGT:GpuSchedPriorityPendingOpsRunner");
    const std::stop_callback wake{stoken, [this] { // out of WaitCarried
                                      submits_made.fetch_add(1, std::memory_order_release);
                                      submits_made.notify_all();
                                  }};

    while (!stoken.stop_requested()) {
        PendingOp op;
        {
            std::unique_lock lk(priority_pending_ops_mutex);
            priority_pending_ops_cv.wait(lk, stoken,
                                         [this] { return !priority_pending_ops.empty(); });
            if (stoken.stop_requested()) {
                break;
            }

            op = std::move(priority_pending_ops.front());
            priority_pending_ops.pop();
        }

        // FEAT-SGT-079 (S4): a label held for the GPU rides the next submit, and between draws those are
        // the command thread's splits, which signal no tick: it waited for the full submit made when the
        // first recorder ran out of work, up to 12 ms later, and GT7's last batch of a frame with it.
        const CarriedBy by = op.ride != 0 || op.by_split ? WaitCarried(op, stoken) : CarriedBy::None;
        if (by == CarriedBy::None && !stoken.stop_requested()) work_semaphore.Wait(op.gpu_tick);
        if (stoken.stop_requested()) {
            break;
        }
        if (op.ride != 0 && follow_requests) {
            (by == CarriedBy::Split ? follow_requests->rides_by_split : follow_requests->rides_by_submit)
                .fetch_add(1, std::memory_order_relaxed);
        }
        if (op.list != 0 && follow_stamps && by == CarriedBy::None) {
            // FEAT-SGT-079 (S3): keyed to a list: also once the submit that carried it is done
            // (in turn the one it was allotted, so this waits for nothing more).
            MergeFollow& m = *follow_stamps;
            u64 signal = 0;
            u32 spins = 0;
            while (!m.StampedSignal(op.owner, op.list, signal) && !stoken.stop_requested()) {
                if (++spins < 64) {
                    std::this_thread::yield();
                } else if (spins > 64 + 40000) { // ~2 s: the allotted tick, counted (must be 0)
                    signal = op.gpu_tick;
                    m.keyed_timeouts.fetch_add(1, std::memory_order_relaxed);
                    break;
                } else {
                    std::this_thread::sleep_for(std::chrono::microseconds{50});
                }
            }
            if (stoken.stop_requested()) {
                break;
            }
            (signal == op.gpu_tick ? m.keyed_same : signal > op.gpu_tick ? m.keyed_later : m.keyed_earlier)
                .fetch_add(1, std::memory_order_relaxed);
            if (signal > op.gpu_tick) {
                work_semaphore.Wait(signal);
            }
        }

        op.callback();
    }
}

void DynamicState::Commit(const Instance& instance, const CmdBuf& cmdbuf) {
    if (dirty_state.viewports) {
        dirty_state.viewports = false;
        cmdbuf.setViewportWithCount(viewports);
    }
    if (dirty_state.scissors) {
        dirty_state.scissors = false;
        cmdbuf.setScissorWithCount(scissors);
    }
    if (dirty_state.depth_test_enabled) {
        dirty_state.depth_test_enabled = false;
        cmdbuf.setDepthTestEnable(depth_test_enabled);
    }
    if (dirty_state.depth_write_enabled) {
        dirty_state.depth_write_enabled = false;
        // Note that this must be set in a command buffer even if depth test is disabled.
        cmdbuf.setDepthWriteEnable(depth_write_enabled);
    }
    if (depth_test_enabled && dirty_state.depth_compare_op) {
        dirty_state.depth_compare_op = false;
        cmdbuf.setDepthCompareOp(depth_compare_op);
    }
    if (dirty_state.depth_bounds_test_enabled) {
        dirty_state.depth_bounds_test_enabled = false;
        if (instance.IsDepthBoundsSupported()) {
            cmdbuf.setDepthBoundsTestEnable(depth_bounds_test_enabled);
        }
    }
    if (depth_bounds_test_enabled && dirty_state.depth_bounds) {
        dirty_state.depth_bounds = false;
        if (instance.IsDepthBoundsSupported()) {
            cmdbuf.setDepthBounds(depth_bounds_min, depth_bounds_max);
        }
    }
    if (dirty_state.depth_bias_enabled) {
        dirty_state.depth_bias_enabled = false;
        cmdbuf.setDepthBiasEnable(depth_bias_enabled);
    }
    if (depth_bias_enabled && dirty_state.depth_bias) {
        dirty_state.depth_bias = false;
        cmdbuf.setDepthBias(depth_bias_constant, depth_bias_clamp, depth_bias_slope);
    }
    if (dirty_state.stencil_test_enabled) {
        dirty_state.stencil_test_enabled = false;
        cmdbuf.setStencilTestEnable(stencil_test_enabled);
    }
    if (stencil_test_enabled) {
        if (dirty_state.stencil_front_ops && dirty_state.stencil_back_ops &&
            stencil_front_ops == stencil_back_ops) {
            dirty_state.stencil_front_ops = false;
            dirty_state.stencil_back_ops = false;
            cmdbuf.setStencilOp(vk::StencilFaceFlagBits::eFrontAndBack, stencil_front_ops.fail_op,
                                stencil_front_ops.pass_op, stencil_front_ops.depth_fail_op,
                                stencil_front_ops.compare_op);
        } else {
            if (dirty_state.stencil_front_ops) {
                dirty_state.stencil_front_ops = false;
                cmdbuf.setStencilOp(vk::StencilFaceFlagBits::eFront, stencil_front_ops.fail_op,
                                    stencil_front_ops.pass_op, stencil_front_ops.depth_fail_op,
                                    stencil_front_ops.compare_op);
            }
            if (dirty_state.stencil_back_ops) {
                dirty_state.stencil_back_ops = false;
                cmdbuf.setStencilOp(vk::StencilFaceFlagBits::eBack, stencil_back_ops.fail_op,
                                    stencil_back_ops.pass_op, stencil_back_ops.depth_fail_op,
                                    stencil_back_ops.compare_op);
            }
        }
        if (dirty_state.stencil_front_reference && dirty_state.stencil_back_reference &&
            stencil_front_reference == stencil_back_reference) {
            dirty_state.stencil_front_reference = false;
            dirty_state.stencil_back_reference = false;
            cmdbuf.setStencilReference(vk::StencilFaceFlagBits::eFrontAndBack,
                                       stencil_front_reference);
        } else {
            if (dirty_state.stencil_front_reference) {
                dirty_state.stencil_front_reference = false;
                cmdbuf.setStencilReference(vk::StencilFaceFlagBits::eFront,
                                           stencil_front_reference);
            }
            if (dirty_state.stencil_back_reference) {
                dirty_state.stencil_back_reference = false;
                cmdbuf.setStencilReference(vk::StencilFaceFlagBits::eBack, stencil_back_reference);
            }
        }
        if (dirty_state.stencil_front_write_mask && dirty_state.stencil_back_write_mask &&
            stencil_front_write_mask == stencil_back_write_mask) {
            dirty_state.stencil_front_write_mask = false;
            dirty_state.stencil_back_write_mask = false;
            cmdbuf.setStencilWriteMask(vk::StencilFaceFlagBits::eFrontAndBack,
                                       stencil_front_write_mask);
        } else {
            if (dirty_state.stencil_front_write_mask) {
                dirty_state.stencil_front_write_mask = false;
                cmdbuf.setStencilWriteMask(vk::StencilFaceFlagBits::eFront,
                                           stencil_front_write_mask);
            }
            if (dirty_state.stencil_back_write_mask) {
                dirty_state.stencil_back_write_mask = false;
                cmdbuf.setStencilWriteMask(vk::StencilFaceFlagBits::eBack, stencil_back_write_mask);
            }
        }
        if (dirty_state.stencil_front_compare_mask && dirty_state.stencil_back_compare_mask &&
            stencil_front_compare_mask == stencil_back_compare_mask) {
            dirty_state.stencil_front_compare_mask = false;
            dirty_state.stencil_back_compare_mask = false;
            cmdbuf.setStencilCompareMask(vk::StencilFaceFlagBits::eFrontAndBack,
                                         stencil_front_compare_mask);
        } else {
            if (dirty_state.stencil_front_compare_mask) {
                dirty_state.stencil_front_compare_mask = false;
                cmdbuf.setStencilCompareMask(vk::StencilFaceFlagBits::eFront,
                                             stencil_front_compare_mask);
            }
            if (dirty_state.stencil_back_compare_mask) {
                dirty_state.stencil_back_compare_mask = false;
                cmdbuf.setStencilCompareMask(vk::StencilFaceFlagBits::eBack,
                                             stencil_back_compare_mask);
            }
        }
    }
    if (dirty_state.primitive_restart_enable) {
        dirty_state.primitive_restart_enable = false;
        cmdbuf.setPrimitiveRestartEnable(primitive_restart_enable);
    }
    if (dirty_state.rasterizer_discard_enable) {
        dirty_state.rasterizer_discard_enable = false;
        cmdbuf.setRasterizerDiscardEnable(rasterizer_discard_enable);
    }
    if (dirty_state.cull_mode) {
        dirty_state.cull_mode = false;
        cmdbuf.setCullMode(cull_mode);
    }
    if (dirty_state.front_face) {
        dirty_state.front_face = false;
        cmdbuf.setFrontFace(front_face);
    }
    if (dirty_state.blend_constants) {
        dirty_state.blend_constants = false;
        cmdbuf.setBlendConstants(blend_constants.data());
    }
    if (dirty_state.color_write_masks) {
        dirty_state.color_write_masks = false;
        if (instance.IsDynamicColorWriteMaskSupported()) {
            cmdbuf.setColorWriteMaskEXT(0, color_write_masks);
        }
    }
    if (dirty_state.line_width) {
        dirty_state.line_width = false;
        cmdbuf.setLineWidth(line_width);
    }
    if (dirty_state.feedback_loop_enabled && instance.IsAttachmentFeedbackLoopLayoutSupported()) {
        dirty_state.feedback_loop_enabled = false;
        cmdbuf.setAttachmentFeedbackLoopEnableEXT(feedback_loop_enabled);
    }
    if (dirty_state.sample_locations) {
        ResendSampleLocations(cmdbuf); // NEO-GTS-508
    }
}

void DynamicState::ResendSampleLocations(const CmdBuf& cmdbuf) {
    dirty_state.sample_locations = false;
    if (sample_locations.samples == 0) {
        return;
    }
    std::array<vk::SampleLocationEXT, 64> storage;
    cmdbuf.setSampleLocationsEXT(SampleLocations::ToVulkan(sample_locations, storage));
}

} // namespace Vulkan
