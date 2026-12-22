// REFACTOR-SGT-308: NativeRenderer's command lists, rendering passes, barriers and GPU timing, moved from vk_rasterizer_native.cpp.
#include <thread>
#include "video_core/renderer_vulkan/vk_lost_book.h" // FEAT-SGT-079 (free15)
#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <exception>
#include <string>

#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"

namespace Vulkan {

namespace {

static bool CanInlineContinuation(std::size_t draws,bool small_batch,bool closing,bool rendering,
                                  bool same_target,bool same_list,bool same_cmd,bool same_epoch,
                                  bool safe) noexcept {
    return draws>0 && draws<8 && !small_batch && !closing && rendering && same_target &&
           same_list && same_cmd && same_epoch && safe;
}
bool ParallelSmallPassBatchEnabled() { static const bool enabled=[] {const char* p=std::getenv("SHADGT_PARALLEL_SMALLPASS_BATCH");return !(p && p[0]=='0' && p[1]=='\0');}();return enabled; }
} // namespace



bool NativeRenderer::RingEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("SHADGT_NATIVE_RING");
        return !value || std::strcmp(value, "0") != 0;
    }();
#ifndef NDEBUG
    static const bool compare = [] {
        const char* value = std::getenv("SHADGT_NATIVE_AB");
        return value && value[0] == '1' && value[1] == '\0';
    }();
    if (enabled && compare) {
        const auto now = std::chrono::steady_clock::now();
        if (ring_ab_start == std::chrono::steady_clock::time_point{}) {
            ring_ab_start = now;
            LOG_INFO(Render_Vulkan, "Native ring comparison window 0: direct");
        }
        const auto window = u64(std::chrono::duration_cast<std::chrono::seconds>(now - ring_ab_start).count() / 10);
        if (window != ring_ab_window) {
            ring_ab_window = window;
            LOG_INFO(Render_Vulkan, "Native ring comparison window {}: {}", window,
                     window % 2 ? "deferred" : "direct");
        }
        return NativeRingWindow(enabled, true, compare, window);
    }
#endif
    return NativeRingWindow(enabled, false, false, 0);
}

void NativeRenderer::ApplyRingPriority(bool enabled) {
    // The scheduler's main ring has exactly one producer. A worker's private
    // chunk must never enqueue a control operation onto that ring directly.
    if (Scheduler::ThreadRing()) return;
    static const bool boost = [] {
        const char* value = std::getenv("SHADGT_NATIVE_GPU_PRIORITY");
        return !(value && value[0] == '0');
    }();
    const bool wanted = enabled && boost;
    if (wanted == command_priority_boosted) return;
    if (auto* ring = r.scheduler.CommandThreadRing()) {
        command_priority_boosted = wanted;
        ring->RecordControl([wanted](Scheduler&) {
            Common::SetCurrentThreadPriority(wanted ? Common::ThreadPriority::High
                                                    : Common::ThreadPriority::Normal);
        });
    }
}

Native::Rhi::CommandList* NativeRenderer::AcquireReplacementList() {
    if (ParallelRingOn() && RingEnabled() && !Native::GpuCheckpoints::Requested() &&
        !Scheduler::ThreadRing()) {
        if (CommandRing* ring = r.scheduler.CommandThreadRing()) {
            if (auto* list = device->AcquireDeferredCommandList(ring)) {
                return list;
            }
        }
    }
    return device->AcquireCommandList(Native::Rhi::CommandListLevel::Secondary);
}

CmdBuf NativeRenderer::StreamCmdOf(Native::Rhi::CommandList& list) const {
    if (const auto* slot = list.NativeHandleSlot()) {
        return CmdBuf{r.scheduler.CommandThreadRing(),
                      reinterpret_cast<const vk::CommandBuffer*>(slot)};
    }
    return CmdBuf{vk::CommandBuffer{Handle<VkCommandBuffer_T>(list.NativeHandle())}};
}

// FEAT-SGT-079 (SHADGT_RECORDER_B, off by default; the plumbing of shadGT PR 92): runs of 4
// passes go in turns to the main record context and to a second one, on the recorder thread. A
// pass starts where a draw's colour and depth targets differ from the draw before (a run of
// dispatches is one pass). Every hand-over splices the open list, so lists run in recording
// order and at most one is open. This checks that a second context records draws as the main
// one does (its own streams, pipelines and dynamic state, bindings scratch, memos and binder);
// nothing runs on a second thread yet. 2 = on and off in turns every 2 s at a frame boundary.
static int RecorderBMode() {
    static const int mode = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B");
        return env && (env[0] == '1' || env[0] == '2') ? env[0] - '0' : 0;
    }();
    return mode;
}

// FEAT-SGT-079 (SHADGT_RECORDER_B_RING=1): the second context records its lists through a
// command ring of its own (and their deferred-list pool is that ring's). At each of its splices
// the main ring replays that ring up to there in place (Scheduler::RecordChunk, on the command
// thread), then runs the list.
// 2: the first context as well (when the second context is in use), so both record alike and the
// main ring carries only the order of their chunks.
static int RecorderBOwnRingMode() {
    static const int mode = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_RING");
        return env && env[0] >= '1' && env[0] <= '3' ? env[0] - '0' : 0;
    }();
    return mode;
}
static bool RecorderBOwnRing() {
    return RecorderBOwnRingMode() != 0;
}

// FEAT-SGT-079 (SHADGT_RECORDER_B_CHUNK=<draws>): the deal inside passes. A pass's first draw and
// every dispatch stay with the main context (GT7's paused Tokyo cockpit frame: 92% of the draws
// that record ordered work are a pass's first); after it, chunks of that many draws go to the
// main and the second context in turns. Each hand-over ends a list and the next one resumes
// the pass. Without it: runs of 4 passes.
static u32 RecorderBChunk() {
    static const u32 chunk = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_CHUNK");
        return env && *env ? u32(std::min<unsigned long>(std::strtoul(env, nullptr, 10), 65536)) : 0u;
    }();
    return chunk;
}

bool NativeRenderer::ChunkGateWanted() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_GATE");
        return env && env[0] == '1' && RecorderBMode() != 0 && RecorderBChunk() != 0;
    }();
    return on;
}

bool NativeRenderer::PerThreadCtxOn() {
    static const bool on = [] {
        const auto is = [](const char* name, char value) {
            const char* env = std::getenv(name);
            return env && env[0] == value;
        };
        return is("SHADGT_RECORDER_B_CTX", '1') && is("SHADGT_RECORDER_B_TAG", '3') &&
               is("SHADGT_RECORDER_B_OWN_LISTS", '1') && RecorderBMode() != 0 && RecorderBChunk() != 0;
    }();
    return on;
}

// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=1, test): the turn word goes. Each recorder thread
// records into its own owner's context and ends and publishes only its own lists; the command
// thread already runs them in job-number order (SHADGT_RECORDER_B_FOLLOW=1). Still in turn.
bool NativeRenderer::DownstreamWanted() {
    static const bool on = [] {
        const auto is = [](const char* name, char value) {
            const char* env = std::getenv(name);
            return env && env[0] == value;
        };
        if (DownstreamLevel() == 0) {
            return false;
        }
        const char* late = std::getenv("SHADGT_RECORDER_B_LATE_PUBLISH");
        const char* why = !is("SHADGT_RECORDER_B_QUEUE", '1')      ? "SHADGT_RECORDER_B_QUEUE=1"
                          : RecorderBOwnRingMode() != 3            ? "SHADGT_RECORDER_B_RING=3"
                          : !is("SHADGT_RECORDER_B_FOLLOW", '1')   ? "SHADGT_RECORDER_B_FOLLOW=1"
                          : !MergeFollowOn()                       ? "SHADGT_RECORDER_B_NUMBERS=2"
                          : !PerThreadCtxOn()                      ? "SHADGT_RECORDER_B_CTX=1 (with _TAG=3, _OWN_LISTS=1, _CHUNK)"
                          : ChunkGateWanted()                      ? "SHADGT_RECORDER_B_GATE off"
                          : late && std::strtoul(late, nullptr, 10) != 0 ? "SHADGT_RECORDER_B_LATE_PUBLISH off"
                          : ParallelRecordingRequested()           ? "parallel recording off"
                          : SnapshotLease::Requested()             ? "snapshot leases off"
                                                                   : nullptr;
        if (why) {
            LOG_WARNING(Render_Vulkan, "FEAT-SGT-079: SHADGT_RECORDER_B_DOWNSTREAM (1-16) is off: it needs {}", why);
            return false;
        }
        LOG_WARNING(Render_Vulkan, "FEAT-SGT-079: downstream ordering (test): each recorder records into and "
                                   "ends only its own context's lists; no recorder reads or writes the turn "
                                   "word (still in turn)");
        return true;
    }();
    return on;
}

int NativeRenderer::DownstreamLevel() {
    // FEAT-SGT-079: 3 = S3, 4 = S4, 5 = S5, 6 = S6; the one parse (DownstreamEnvLevel).
    static const int level = DownstreamEnvLevel();
    return level;
}

bool NativeRenderer::S4() const {
    return DownstreamLevel() >= 4 && S3() && !r.instance.IsIntel(); // FEAT-SGT-079
}

void NativeRenderer::PushRequest(u32 kind, const std::array<u64, 3>& words) {
    const Stream& s = Ctx().stream;
    const u64 key = s.list && s.job_first != 0 ? s.job_first : AmdGpu::DrawPipe::JobNumber();
    const u32 context = ContextIndex();
    std::scoped_lock lock{order_mutex};
    PushRequestLocked(context, kind, words, key);
}

bool NativeRenderer::Downstream() const {
    if (!DownstreamWanted()) {
        return false;
    }
    if (r.liverpool->SecondQueueOn()) {
        return true;
    }
    static const bool logged = [] {
        // FEAT-SGT-079 (free5): logged once, at the first ask that finds the second queue not set up
        // (start-up asks come before Liverpool sets it); asks after it is set up find it on.
        LOG_WARNING(Render_Vulkan, "FEAT-SGT-079: SHADGT_RECORDER_B_DOWNSTREAM (1-16) is off for now: the second queue "
                                   "(SHADGT_RECORDER_B_QUEUE=1) is not set up yet (logged once)");
        return true;
    }();
    (void)logged;
    return false;
}

int NativeRenderer::ThreadOwner() {
    // FEAT-SGT-079 (free52): a recorder past the first by its owner index (the second: 1, as before).
    return AmdGpu::Liverpool::OnSecondRecorder() ? int(RecorderSlotHere()) : AmdGpu::Liverpool::OnFirstRecorder() ? 0 : -1;
}

u32 NativeRenderer::RecorderSlotHere() {
    return AmdGpu::Liverpool::OnSecondRecorder() ? std::max(1u, AmdGpu::Liverpool::RecorderOwner()) : 0u;
}

void NativeRenderer::NoteTurnWord(bool write) {
    if (Downstream() && ThreadOwner() >= 0) {
        (write ? downstream_books.turn_writes : downstream_books.turn_reads).fetch_add(1, std::memory_order_relaxed);
    }
}

NativeRenderer::RecordContext& NativeRenderer::CtxUnbound() const {
    auto& self = const_cast<NativeRenderer&>(*this);
    if (!Downstream()) {
        return *self.current_context.load(std::memory_order_relaxed);
    }
    auto& d = self.downstream_books;
    const int owner = ThreadOwner();
    if (owner < 0) {
        // FEAT-SGT-079 (downstream): serial work on a thread with no owner (the present path)
        // records into the first context, never the turn's.
        if (AmdGpu::DrawPipe::OwnerListOpen(1)) d.unowned_open.fetch_add(1, std::memory_order_relaxed);
        return self.main_record_context;
    }
    if (RecordContext* own = self.OwnContext(u32(owner))) {
        t_ctx = own; // a recorder thread binds its own owner's context, once
        d.bound.fetch_add(1, std::memory_order_relaxed);
        return *own;
    }
    d.bound_none.fetch_add(1, std::memory_order_relaxed);
    return self.main_record_context;
}

void NativeRenderer::CtxCheckOwner(u32 site, RecordContext* mine) {
    // FEAT-SGT-079 (downstream): the thread's context against its job's owner's, not the turn.
    if (AmdGpu::DrawPipe::JobNumber() == 0 || AmdGpu::DrawPipe::JobItem()) {
        return;
    }
    RecordContext* owner = OwnContext(AmdGpu::DrawPipe::JobOwnerOf(AmdGpu::DrawPipe::JobNumber())); // free52: by index
    if (owner && mine != owner) {
        ctx_differs[site].fetch_add(1, std::memory_order_relaxed);
    }
}

void NativeRenderer::DrainOwnBinder() const {
    if (auto* binder = CtxBinder()) {
        binder->Drain();
    }
}

bool NativeRenderer::EndOwnList(u32 place) {
    // FEAT-SGT-079 (downstream): the calling thread ends and publishes its own context's list.
    RecordContext& own = Ctx();
    const u32 me = ContextIndex();
    auto& d = downstream_books;
    const bool s3 = S3();
    if (s3) ResolveParkedEnds(int(me), false); // FEAT-SGT-079 (S3): its earlier lists' ends
    if (!own.stream.list && (own.hud_stream.list || own.hud_black_stream.list)) {
        if (temporal.hud_batch_open) {
            // Before, the next owner's first draw that is not a HUD draw closed this owner's batch
            // (its HUD lists ran before that draw); the owner closes it itself now, counted.
            d.hud_closed.fetch_add(1, std::memory_order_relaxed);
            CloseHudBatch();
        } else {
            d.refused.fetch_add(1, std::memory_order_relaxed); // they run at its next main list's end
            if (me == 0) ReportHandOver();
            return false;
        }
    }
    // Shadow: in job order this end comes after every other owner's earlier jobs were published
    // (always, in turn); counted where not.
    const u64 position = AmdGpu::DrawPipe::JobNumber();
    const u32 owners = std::min<u32>(AmdGpu::DrawPipe::OwnerCount(), DownstreamOwners);
    bool out_of_place = false;
    for (u32 o = 0; position != 0 && o < owners; ++o) {
        out_of_place = out_of_place || (o != me && AmdGpu::DrawPipe::OwnerMark(o) <
                                                       AmdGpu::DrawPipe::OwnerJobsBefore(o, position));
    }
    if (!own.stream.list) {
        own.targets_memo.valid = false;
        if (me == 0) ReportHandOver();
        return true;
    }
    d.ends.fetch_add(1, std::memory_order_relaxed);
    d.ends_short.fetch_add(out_of_place, std::memory_order_relaxed);
    const u64 list_last = own.stream.job_last; // FEAT-SGT-079 (S2): the hand-over request's job
    const u64 list_commands = own.stream.commands;
    d.spliced[me].fetch_add(own.stream.commands, std::memory_order_release);
    order_place = place;
    Splice();
    order_place = 0;
    // The GPU feed by the hand-over's rule (PERF-SGT-450), from each owner's own count of the
    // commands it spliced; only the first owner, the main ring's one producer, submits.
    bool feed = false;
    bool enough = false, idle = false; // FEAT-SGT-079 (S3): the decision's halves, for the shadow
    std::array<u64, DownstreamOwners> now{};
    if (const u32 feed_min = FeedGpuMin(); feed_min != 0) {
        u64 unfed = 0;
        for (u32 o = 0; o < owners; ++o) {
            now[o] = d.spliced[o].load(std::memory_order_acquire);
            unfed += now[o] - d.fed_through[o].load(std::memory_order_relaxed);
        }
        if (unfed >= feed_min) {
            enough = true;
            if (me != 0) {
                second_feeds_left.fetch_add(1, std::memory_order_relaxed);
            } else if (const u64 tick = r.scheduler.CurrentTick(); tick > 1 && r.scheduler.IsFree(tick - 1)) {
                feed = true;
                idle = true;
            }
        }
    }
    // FEAT-SGT-079 (S3): what one list gives up waits for list marks, not rotations.
    const bool rotate = retires_held && !s3;
    // FEAT-SGT-079 (S4): the command thread feeds; the rule above is kept as its shadow.
    const bool ct_feeds = merge_follow.ct_feeds && DownstreamLevel() >= 4;
    if (DownstreamLevel() >= 2) {
        // FEAT-SGT-079 (S2): what this end does, for the command thread to meet in job order after
        // the list; written before the feed's submit closes the run, so it is in the list's run.
        // The feed is still made here (see the design note); with S3 the command thread decides
        // it again from what these records carry, compared only; with S4 it makes it.
        std::scoped_lock lock{order_mutex};
        u64 bits = u64(feed) | (u64(rotate) << 1) | (u64(out_of_place) << 2);
        if (s3) bits |= (u64(enough) << 3) | (u64(idle) << 4) | (u64{1} << 5);
        if (ct_feeds) bits |= u64{64};
        PushRequestLocked(me, Scheduler::MergeFollow::HandOver, {bits, s3 ? list_commands : 0, 0}, list_last);
    }
    if (ct_feeds) {
        if (me == Scheduler::MergeFollow::MainOwner) {
            // The command thread may cut the primary right after this record: what this thread
            // records on the main ring from here sets its state again (as after a submit).
            r.scheduler.GetDynamicState().Invalidate();
        }
        if (feed) { // the shadow's own books, as if it had fed
            for (u32 o = 0; o < owners; ++o) d.fed_through[o].store(now[o], std::memory_order_relaxed);
        }
        feed = false;
    }
    if (feed) {
        GateNote(GateSite::Submit);
        r.scheduler.Flush();
        for (u32 o = 0; o < owners; ++o) d.fed_through[o].store(now[o], std::memory_order_relaxed);
        d.feeds.fetch_add(1, std::memory_order_relaxed);
        d.feeds_short.fetch_add(out_of_place, std::memory_order_relaxed);
    }
    DrainOwnBinder(); // no bind job still reads the list just ended
    if (rotate) { // the list beside what was given up is published
        device->RotateRetires();
        d.rotations.fetch_add(1, std::memory_order_relaxed);
        d.rotations_short.fetch_add(out_of_place, std::memory_order_relaxed);
    } else if (retires_held) {
        retire_marks.rotations_skipped.fetch_add(1, std::memory_order_relaxed); // FEAT-SGT-079 (S3)
    }
    // Its targets are looked up again after the other owner's work.
    own.targets_memo.valid = false;
    if (me == 0) ReportHandOver();
    return true;
}

void NativeRenderer::ReportDownstream() {
    auto& d = downstream_books;
    const auto now = std::chrono::steady_clock::now();
    if (now - d.reported < std::chrono::seconds{10}) {
        return;
    }
    if (d.reported != std::chrono::steady_clock::time_point{}) {
        const auto take = [](std::atomic<u64>& v) { return v.exchange(0, std::memory_order_relaxed); };
        const auto p = AmdGpu::DrawPipe::TakeDownstreamCounts();
        LOG_WARNING(Render_Vulkan,
                    "FEAT-SGT-079 downstream in 10 s: turn-word reads on recorder threads {}, writes {}; "
                    "lists published by a thread not their owner's {} (by threads with no owner {}); own list "
                    "ends {} (held back for HUD lists {}, HUD batch closed by its owner {}, with another owner's "
                    "earlier jobs unpublished {}); GPU "
                    "feeds {} (with another owner's earlier jobs unpublished {}); retire rotations {} (with "
                    "another owner's earlier jobs unpublished {}); idle closes {}; hand-overs the deal would "
                    "have made {}; contexts bound by thread {} (none yet {}); CPU write-backs another context "
                    "held {}; context reads off the recorders while the second owner's list was open {}; "
                    "urgent runs {} and idle hooks {} by place (ahead of the turn {}, short mark so by the turn "
                    "{}); early-fence windows released {} (before the total rule {})",
                    take(d.turn_reads), take(d.turn_writes), take(d.foreign_publish), take(d.unowned_publish),
                    take(d.ends), take(d.refused), take(d.hud_closed), take(d.ends_short), take(d.feeds),
                    take(d.feeds_short),
                    take(d.rotations), take(d.rotations_short), take(d.closes), take(d.late_not_made),
                    take(d.bound), take(d.bound_none), take(d.writebacks_other), take(d.unowned_open),
                    p.urgent_runs, p.idle_runs, p.ahead_of_turn, p.gave_up, p.windows, p.windows_differ);
        if (DownstreamLevel() >= 2) ReportRequests();
    }
    d.reported = now;
}

void NativeRenderer::ReportRequests() {
    using Follow = Scheduler::MergeFollow;
    Follow& f = merge_follow;
    auto& d = downstream_books;
    const auto take = [](std::atomic<u64>& v) { return v.exchange(0, std::memory_order_relaxed); };
    u64 other_done = 0;
    for (u32 k = Follow::HandOver + 1; k < Follow::KindCount; ++k) other_done += take(f.req_done[k]);
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-079 downstream requests in 10 s: written: list ends {}, hand-overs {} (dropped {}, "
                "queue full {}); run by the command thread: list ends {}, hand-overs {}, other {}; met below "
                "the last job run {}, after their owner's next list had run {}, after waiting 50 ms for a mark "
                "{} (waits {}; free15: the owner waited for with a list open {}, with none {}), beside another owner's lower-key list {}; longest in the queue {} us; hand-over "
                "records met {} (reporting a GPU feed {} and a retire rotation {}, both still done on the "
                "recorder), at a different place than the recorder's {}; list ticks against the submit "
                "that carried them: as allotted {}, later {}, earlier {}; lists published off the recorders: "
                "by the game-command thread {}, by others {} | free16: owners asked to publish an open list {}: published "
                "{}, HUD batch closed {}, nothing to publish (none open, or HUD lists that go with the next main "
                "list) {}, not on its own context {}; open flags left with no list open, cleared {} | free17: mark "
                "book {}: lists entered {}, held back by the late test {}, full {}; lists published holding a job "
                "at or below their owner's mark at publish (free16's mark only: the book's cannot pass a list it holds), "
                "by owner: {}; at the sequencer, lists run after their owner's mark was relied on for one of "
                "their jobs (a mark that lied; must be 0), by owner: {}",
                take(d.req_written[Follow::ListEnd]), take(d.req_written[Follow::HandOver]), take(d.req_dropped),
                take(d.req_full), take(f.req_done[Follow::ListEnd]), take(f.req_done[Follow::HandOver]),
                other_done, take(f.req_back), take(f.req_past), take(f.req_timeouts), take(f.req_waits),
                take(f.req_wait_open[0]), take(f.req_wait_open[1]), take(f.req_cross), take(f.req_wait_max_ns) / 1000, take(f.handovers), take(f.handover_feeds),
                take(f.handover_rotations), take(f.handover_moved), take(f.tick_same), take(f.tick_later),
                take(f.tick_earlier), take(d.unowned_where[0]), take(d.unowned_where[1]), take(f.publish_asks),
                take(publish_answers[0]), take(publish_answers[1]), take(publish_answers[2]), take(publish_answers[3]),
                take(publish_answers[4]),
                AmdGpu::DrawPipe::book_on.load(std::memory_order_relaxed) ? "on (the mark is the book's)"
                    : BookKept() ? "kept (the mark is free16's, checked)" : "off",
                take(book_lists), take(book_late), AmdGpu::DrawPipe::TakeBookFull(), [&] {
                    std::string lies;
                    for (auto& n : book_lies) lies += (lies.empty() ? "" : ", ") + std::to_string(take(n));
                    return lies;
                }(), [&] {
                    std::string lies;
                    for (auto& n : f.mark_lies) lies += (lies.empty() ? "" : ", ") + std::to_string(take(n));
                    return lies;
                }());
    // FEAT-SGT-079 (free18): level-3 holes and the composition by job.
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-079 free18: null storage buffers a stage writes {} (in a draw's stretch without `mutex` {}), "
                "read only {}; null storage images {} (without `mutex` {}; by why: empty T# {}, no GPU mapping {}, no "
                "format {}, geometry {}, no backing {}, special slot {}, no picture made {}, no storage use or "
                "nothing to read {}, a picture with no storage view {}) | render targets made behind a texture of memory made by a later job {} (must "
                "be 0) | quiet texture hits checked under `mutex` {}: another picture found {}, of them a drawn "
                "target where the hit held a texture of memory {}, an upload due left out {} | composition by job: "
                "roles {}, arrival order would have differed {}, frames whose HUD draws saw no scene reach the "
                "layer {} (the gap to watch), scene draws after HUD draws of their frame {}",
                take(null_storage_split[0]), take(null_storage_split[3]), take(null_storage_split[1]),
                take(null_storage_split[2]), take(null_storage_split[4]), take(null_image_why[0]),
                take(null_image_why[1]), take(null_image_why[2]), take(null_image_why[3]), take(null_image_why[4]),
                take(null_image_why[5]), take(null_image_why[6]), take(null_image_why[7]), take(null_image_why[8]),
                target_behind.load(std::memory_order_relaxed), take(quiet_checks[0]), take(quiet_checks[1]),
                take(quiet_checks[2]), take(quiet_checks[3]), take(compose_counts[0]), take(compose_counts[1]),
                take(compose_counts[2]), take(compose_counts[3]));    if (!S3()) {
        return;
    }
    // FEAT-SGT-079 (S3): list-marked retires, list-keyed list ends, the feed's shadow.
    u64 in_queue = 0;
    for (auto& q : f.requests) {
        in_queue += q.head.load(std::memory_order_relaxed) - q.tail.load(std::memory_order_relaxed);
    }
    RetireMarks& k = retire_marks;
    u64 batches_waiting = 0;
    {
        std::scoped_lock lock{k.mutex};
        batches_waiting = k.entries.size();
    }
    const auto [objects_waiting, objects_freed] = device->RetireMarkCounts();
    ParkBooks& p = park_books;
    static constexpr std::array<const char*, ParkSites> sites{
        "lists done", "temporal seals", "pipeline owners", "write-back plans", "upload chunks and pools",
        "snapshots", "HUD lists", "seals with no list"};
    std::string by_site;
    const u64 parked_now = p.kept.load(std::memory_order_relaxed);
    for (u32 i = 0; i < ParkSites; ++i) {
        by_site += fmt::format("{}{} {}/{}/{}", i ? ", " : "", sites[i], take(p.parked[i]), take(p.resolved[i]),
                               take(p.differ[i]));
    }
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-079 downstream S3 in 10 s: retire batches marked {} ({} objects, {} given up off the "
                "recorders); resolved by the command thread {} ({} objects timed); resolved while a list they "
                "name had not run yet {} (must be 0); still waiting {} batches, {} objects (checks that waited "
                "for an open list {}, for a submit {}); rotations no longer made {}; lists not merged {}; lists "
                "no mark can name {} (must be 0) | list "
                "ends kept/done/with another tick than allotted: {}; kept now {}; done at teardown unstamped {} | "
                "GPU work keyed to its list: CPU write-backs {}, fill receipts {}, leases {}; its list's submit "
                "was the one allotted {}, a later one {} (0 in turn), an earlier one (allotted kept) {}, not "
                "stamped in 2 s {} (must be 0) | "
                "feed: by the recorder {}, the command "
                "thread would {}; enough commands differs {} (must be 0), GPU idle differs {} | command thread: "
                "on requests {} us, at submits {} us | requests written with no run open {} (longest {} us), "
                "in the queues now {}",
                take(k.made), take(k.objects), take(k.unowned), take(k.resolved), objects_freed, take(k.early),
                batches_waiting, objects_waiting, take(k.waits_open), take(k.waits_stamp),
                take(k.rotations_skipped), take(k.unmerged), take(k.untracked), by_site, parked_now,
                take(p.forced), take(p.keyed[0]), take(p.keyed[1]), take(p.keyed[2]), take(f.keyed_same),
                take(f.keyed_later), take(f.keyed_earlier), take(f.keyed_timeouts), take(f.recorder_feeds), take(f.ct_would_feed),
                take(f.feed_threshold_differs), take(f.feed_idle_differs), take(f.ct_request_ns) / 1000,
                take(f.ct_stamp_ns) / 1000, take(f.req_parked), take(f.req_parked_max_ns) / 1000, in_queue);
    if (S13()) ReportS13(); // FEAT-SGT-079 (S13): the other region readers read the view
    if (S14()) ReportS14(); // FEAT-SGT-079 (S14): the writers plan from it too
    if (S16()) ReportV1(); // FEAT-SGT-079 (S16): the mirror index's intents and views, generations
    if (S15()) ReportS15(); // FEAT-SGT-079 (S15): makes carry out that plan
    if (S12()) ReportS12(); // FEAT-SGT-079 (S12): regions taken out kept until freed by stamp
    if (S11()) ReportS11(); // FEAT-SGT-079 (S11): recorders read the region map's view
    if (S10()) ReportS10(); // FEAT-SGT-079 (S10): region map intents
    if (S9()) ReportS9(); // FEAT-SGT-079 (S9): page tickets
    if (validate) ReportValidate(); // FEAT-SGT-079 (free3)
    if (S8()) ReportS8(); // FEAT-SGT-079 (S8): first, it reads S5's user check
    if (S7()) ReportS7(); // FEAT-SGT-079 (S7): first, it reads S5's user check
    if (S6()) ReportS6(); // FEAT-SGT-079 (S6): first, it reads S5's user check
    if (S5()) ReportS5(); // FEAT-SGT-079 (S5)
    if (!f.ct_feeds) {
        return;
    }
    // FEAT-SGT-079 (S4): the GPU feed made by the command thread.
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-079 downstream S4 in 10 s: feeds made by the command thread {} (feed points from "
                "long lists {}); the recorder's old rule would have fed {}; wanted and not made: arena binds "
                "queued {}, record met outside its run {}; not made: GPU busy by what it submitted {}, too few "
                "commands {} | longest wait to be fed {} us, waits longer than the submit interval before {}, "
                "times it ran out of commands with work unsubmitted and the GPU idle {} | submits: split here "
                "{}, flushes {}, with semaphores or a fence {}, finishes {}, waits for an unsubmitted tick {} | "
                "checks (must be 0): work ticks handed out on the command thread {}, two submits at once {}, "
                "submits with no room to wait for the last split {} | command thread on feeds {} us",
                take(f.feeds_made), take(f.feed_points), take(f.recorder_would), take(f.refused_binds),
                take(f.refused_run), take(f.not_idle), take(f.not_enough), take(f.unfed_max_ns) / 1000,
                take(f.unfed_long), take(f.stranded), take(f.submits[0]), take(f.submits[1]), take(f.submits[2]),
                take(f.submits[3]), take(f.submits[4]), take(f.ct_ticks), take(f.two_threads),
                take(f.split_wait_full), take(f.ct_feed_ns) / 1000);
}

void NativeRenderer::ChunkGateClose(bool next_on) {
    auto& g = chunk_gate;
    const auto generation = ChunkGateGenerations();
    NoteTurnWord(false); // FEAT-SGT-079
    const u32 kind = current_context != &main_record_context;
    if (g.on) {
        if (!g.changed) g.pictures_clean = u32(g.pictures.size());
        ++g.chunks[kind];
        g.binds[kind] += g.bound.size();
        g.lookups[kind] += g.pictures.size();
        if (g.prev_moved != std::array<bool, 4>{}) {
            ++g.moved[kind];
            for (u32 i = 0; i < 4; ++i) g.moved_by[i] += g.prev_moved[i];
            bool any_change = false, hit = false, hit_clean = false;
            for (const auto& change : g.changes) {
                if (change.chunk + 1 != g.chunk) continue;
                any_change = true;
                for (u32 i = 0; i < g.bound.size() && !hit_clean; ++i) {
                    if (change.begin < g.bound[i].end && change.end > g.bound[i].begin) {
                        hit = true;
                        hit_clean = i < g.bound_clean;
                    }
                }
            }
            const bool buffers_moved = g.prev_moved[0] || g.prev_moved[1] || g.prev_moved[2];
            g.moved_unlogged[kind] += buffers_moved && !any_change;
            g.compared[kind] += any_change;
            g.hits[kind] += hit;
            g.hits_clean[kind] += hit_clean;
            // A picture made over a range this chunk looks up is no conflict: both recorders ask
            // the registry, which makes it once. One evicted or reused is.
            bool picture_hit = false, picture_clean = false;
            if (g.prev_moved[3]) {
                ++g.picture_compared[kind];
                u32 clean_kinds = 0;
                const u32 kinds = registry->ChangedBetween(g.before_pictures, g.generation[3], g.pictures,
                                                           g.pictures_clean, clean_kinds);
                const u32 real = (1u << 2) | (1u << 3) | (1u << 8);
                picture_hit = (kinds & real) != 0;
                picture_clean = (clean_kinds & real) != 0;
                g.picture_hits[kind] += (kinds & 0xff) != 0;
                g.picture_made_only[kind] += (kinds & 0xff) == (1u << 1);
                g.picture_evicted[kind] += (kinds & (1u << 2)) != 0;
                g.picture_reused[kind] += (kinds & (1u << 3)) != 0;
                g.picture_hits_clean[kind] += picture_clean;
                g.picture_lost[kind] += (kinds & (1u << 8)) != 0;
            }
            // What two recorders would do: record the chunk again (possible when the hit is in
            // its clean part), or have recorded it in turn.
            g.again[kind] += hit || picture_hit || (buffers_moved && !any_change);
            g.again_clean[kind] += hit_clean || picture_clean;
        }
        for (u32 i = 0; i < 4; ++i) g.prev_moved[i] = generation[i] != g.generation[i];
        std::erase_if(g.changes, [&](const ChunkGate::Change& change) { return change.chunk != g.chunk; });
        const auto now = std::chrono::steady_clock::now();
        if (now - g.reported >= std::chrono::seconds{10}) {
            if (g.reported != std::chrono::steady_clock::time_point{}) {
                std::string text;
                for (u32 k = 0; k < 2; ++k) {
                    text += fmt::format(
                        " | {} context: {} chunks, {} works, {} binds and {} picture lookups noted, a generation "
                        "moved in the chunk before {}; buffers: {} moved with no logged range, compared {}, hits "
                        "{} ({} clean); pictures: compared {}, touched {} (only made {}, evicted {}, reused {}; "
                        "{} real in the clean part), log too short {}; to record again {} ({} of them clean)",
                        k ? "second" : "main", g.chunks[k], g.works[k], g.binds[k], g.lookups[k], g.moved[k],
                        g.moved_unlogged[k], g.compared[k], g.hits[k], g.hits_clean[k], g.picture_compared[k],
                        g.picture_hits[k], g.picture_made_only[k], g.picture_evicted[k], g.picture_reused[k],
                        g.picture_hits_clean[k], g.picture_lost[k], g.again[k],
                        g.again_clean[k]);
                }
                LOG_WARNING(Render_Vulkan,
                            "FEAT-SGT-079 gate in 10 s:{} | moved by: buffers {}, hard {}, unmap {}, pictures {}"
                            "; {} ranges logged, {} chunks closed early, {} calls from other threads",
                            text, g.moved_by[0], g.moved_by[1], g.moved_by[2], g.moved_by[3], g.logged,
                            g.overflows, g.foreign.exchange(0));
            }
            g.reported = now;
            g.chunks = {}; g.works = {}; g.binds = {}; g.moved = {}; g.moved_unlogged = {};
            g.compared = {}; g.hits = {}; g.hits_clean = {}; g.moved_by = {};
            g.lookups = {}; g.picture_compared = {}; g.picture_hits = {}; g.picture_hits_clean = {};
            g.picture_lost = {}; g.again = {}; g.again_clean = {};
            g.picture_made_only = {}; g.picture_evicted = {}; g.picture_reused = {};
            g.logged = g.overflows = 0;
        }
    } else {
        g.prev_moved = {};
        g.changes.clear();
    }
    ++g.chunk;
    g.on = next_on;
    g.owner = std::this_thread::get_id();
    g.before_pictures = g.generation[3];
    g.generation = generation;
    g.changed = false;
    g.bound_clean = 0;
    g.bound.clear();
    g.pictures_clean = 0;
    g.pictures.clear();
    Native::ImageRegistry::NoteLookupsInto(next_on ? &g.pictures : nullptr);
}

bool NativeRenderer::RecorderBOn() {
    const int mode = RecorderBMode();
    if (mode != 2) {
        return mode == 1;
    }
    static u64 seen_frame = ~u64{0};
    static bool on = false;
    static auto since = std::chrono::steady_clock::now();
    if (seen_frame != frame) {
        seen_frame = frame;
        const auto now = std::chrono::steady_clock::now();
        if (now - since >= std::chrono::seconds{2}) {
            on = !on;
            since = now;
        }
    }
    return on;
}

bool Rasterizer::SecondRecorderMayTake() {
    return native && native->SecondRecorderMayTake();
}

void Rasterizer::LeaveToOwner(bool second) {
    if (native) native->LeaveToOwner(second);
}

void Rasterizer::PublishLateList() {
    if (native) native->PublishLateList();
}

bool Rasterizer::SecondContextCurrent() const {
    return native && native->SecondContextCurrent();
}

// FEAT-SGT-079 (free4): the main ring's emit watch with SHADGT_RECORDER_B_FREE=3: a draw running
// without `mutex` takes it before it records on the main ring (the present path and the other
// threads that record there hold `mutex`). Keeps the LOCKS=1 count it replaces.
static bool g_free_main_emit_counts = false;

// FEAT-SGT-079 (free5): with SHADGT_RECORDER_B_FREE=2 or 3 in force, a process that ends by abort,
// std::terminate or a CRT invalid-parameter stop (the free4 run's 0xc0000409 in ucrtbase) writes one
// line first: the thread, its job and free level, whether it held `mutex`, the reason and a short
// stack (module+offset), then flushes the log. Installed once (abort and invalid parameter for the
// process; std::terminate per thread, on the recorders as they open a free draw).
#ifdef _WIN32
static void FreeLastGasp(const char* what) noexcept {
    static std::atomic<bool> once{false};
    if (once.exchange(true)) return;
    namespace L = Native::LockTime;
    char name[96] = "?";
    PWSTR desc = nullptr;
    if (SUCCEEDED(GetThreadDescription(GetCurrentThread(), &desc)) && desc) {
        WideCharToMultiByte(CP_UTF8, 0, desc, -1, name, sizeof(name) - 1, nullptr, nullptr);
        LocalFree(desc);
    }
    const u64 job = AmdGpu::DrawPipe::JobNumber();
    const bool in_free = L::t_free.m != nullptr;
    const bool held = L::t_state.depth != 0 || L::t_free.held;
    char stack[1024] = "";
    size_t used = 0;
    void* frames[16];
    const USHORT count = RtlCaptureStackBackTrace(1, 16, frames, nullptr);
    for (USHORT i = 0; i < count && used + 80 < sizeof(stack); ++i) {
        HMODULE module = nullptr;
        char path[MAX_PATH] = "?";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               static_cast<LPCSTR>(frames[i]), &module)) {
            GetModuleFileNameA(module, path, sizeof(path));
        }
        const char* base = std::strrchr(path, '\\');
        const int n = std::snprintf(stack + used, sizeof(stack) - used, " %s+0x%llx", base ? base + 1 : path,
                                    static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(frames[i]) -
                                                                    reinterpret_cast<uintptr_t>(module)));
        if (n <= 0) break;
        used += size_t(n);
    }
    std::fprintf(stderr,
                 "FEAT-SGT-079 free5 last gasp: %s on thread %s; job %llu, free level %u (configured %u); in a "
                 "free draw %d, holds `mutex` %d (LOCKTIME depth %u); stack:%s\n",
                 what, name, static_cast<unsigned long long>(job), job ? L::FreeLevelOf(job) : 0u,
                 L::FreeConfigured(), in_free ? 1 : 0, held ? 1 : 0, unsigned(L::t_state.depth), stack);
    std::fflush(stderr);
    LOG_CRITICAL(Render_Vulkan,
                 "FEAT-SGT-079 free5 last gasp: {} on thread {}; job {}, free level {} (configured {}); in a free "
                 "draw {}, holds `mutex` {} (LOCKTIME depth {}); stack:{}",
                 what, name, job, job ? L::FreeLevelOf(job) : 0u, L::FreeConfigured(), in_free, held,
                 unsigned(L::t_state.depth), stack);
    Common::Log::Flush();
    std::this_thread::sleep_for(std::chrono::milliseconds{200});
    Common::Log::Flush();
}

static void FreeOnTerminate() {
    const char* what = "std::terminate";
    std::string text;
    if (const std::exception_ptr e = std::current_exception()) {
        try {
            std::rethrow_exception(e);
        } catch (const std::exception& x) {
            text = std::string{"std::terminate, exception: "} + x.what();
            what = text.c_str();
        } catch (...) {
            what = "std::terminate, a non-std exception";
        }
    }
    FreeLastGasp(what);
    std::abort();
}
#endif

void NativeRenderer::FreeThreadGasp() {
#ifdef _WIN32
    thread_local bool installed = false;
    if (installed || !Native::LockTime::g_free_allowed.load(std::memory_order_relaxed)) return;
    installed = true;
    std::set_terminate(&FreeOnTerminate);
#endif
}

#ifdef _WIN32
// FEAT-SGT-079 (free9): an access violation (the free8 crash) is neither abort nor terminate: the
// process's unhandled-exception filter writes the line too, then hands over to the filter that was
// there (the launcher's FATAL report). Not a vectored handler: those see every fault first, also
// the ones a guarded copy or the page watch handle.
static LPTOP_LEVEL_EXCEPTION_FILTER g_free_prev_filter = nullptr;
static LONG WINAPI FreeUnhandledFilter(EXCEPTION_POINTERS* info) {
    char what[128] = "unhandled exception";
    if (info && info->ExceptionRecord) {
        const EXCEPTION_RECORD& e = *info->ExceptionRecord;
        std::snprintf(what, sizeof(what), "unhandled exception 0x%08lx at %p (access %llu of %p)",
                      static_cast<unsigned long>(e.ExceptionCode), e.ExceptionAddress,
                      static_cast<unsigned long long>(e.NumberParameters >= 2 ? e.ExceptionInformation[0] : 0),
                      e.NumberParameters >= 2 ? reinterpret_cast<void*>(e.ExceptionInformation[1]) : nullptr);
    }
    FreeLastGasp(what);
    return g_free_prev_filter ? g_free_prev_filter(info) : EXCEPTION_CONTINUE_SEARCH;
}
#endif

static void FreeInstallGasp() {
#ifdef _WIN32
    g_free_prev_filter = SetUnhandledExceptionFilter(&FreeUnhandledFilter); // FEAT-SGT-079 (free9)
    std::signal(SIGABRT, [](int) { FreeLastGasp("abort (SIGABRT)"); });
    _set_invalid_parameter_handler(
        [](const wchar_t*, const wchar_t*, const wchar_t*, unsigned, uintptr_t) {
            FreeLastGasp("CRT invalid parameter");
            std::abort(); // with a handler set the CRT would return to the caller
        });
    _set_purecall_handler([] { FreeLastGasp("pure virtual call"); });
#endif
}
void NativeRenderer::FreeMainEmit() {
    Native::LockTime::FreeEscalate(3);
    if (g_free_main_emit_counts) CountSecondEmit();
}

void NativeRenderer::FreeCheckAllowed() {
    // FEAT-SGT-079 (free4): on the frame thread (FindDisplay, under `mutex`), until decided once.
    namespace L = Native::LockTime;
    static bool decided = false;
    if (decided || L::FreeConfigured() < 2) return;
    bool strict = false;
    {
        std::scoped_lock order_lock{order_mutex}; // merge_follow's stops and mode are set under it
        if (!r.liverpool->SecondQueueOn() || !merge_follow.stops) return; // not started yet
        strict = merge_follow.strict;
    }
    decided = true;
    const char* missing = !Downstream()                    ? "SHADGT_RECORDER_B_DOWNSTREAM (1-16)"
                          : !strict                        ? "SHADGT_RECORDER_B_FOLLOW=1"
                          : !KeepsOn()                     ? "SHADGT_RECORDER_B_KEEPS=1"
                          : !L::FreeConvert()              ? "SHADGT_RECORDER_B_CONVERT=1"
                          : LatePublishEvery() != 0        ? "SHADGT_RECORDER_B_LATE_PUBLISH off"
                          : !AmdGpu::DrawPipe::JobBooksOn() ? "SHADGT_RECORDER_B_NUMBERS=2"
                                                           : nullptr;
    if (missing) {
        LOG_WARNING(Render_Vulkan, "FEAT-SGT-079 free4: SHADGT_RECORDER_B_FREE={} is not in force (needs {}): "
                                   "level 1 (count only)",
                    L::FreeConfigured(), missing);
        return;
    }
    free_renderer = this;
    CommandRing::space_wait_hook.store(&NativeRenderer::FreeSpaceWait, std::memory_order_relaxed);
    L::g_free_allowed.store(true, std::memory_order_release);
    FreeInstallGasp(); // FEAT-SGT-079 (free5)
    FreeThreadGasp();
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-079 free4: SHADGT_RECORDER_B_FREE={} in force: draws do not wait for the turn{}; the "
                "first owner's hand-over does not either; the sequencer orders the lists by job number and a "
                "closed run waits up to 50 ms for an owner's earlier lists; the second owner asks the first to "
                "open a run",
                L::FreeConfigured(),
                L::FreeConfigured() == 3 ? " and run without `mutex` from the end of their preamble until a "
                                           "free mark, a hard ordered bit, a mutex-only site or a main-ring "
                                           "command needs it (then to the draw's end)"
                                         : "");
    // FEAT-SGT-079 (free10): the bisect switches, when set.
    if (L::FreeKeepsTurn() || L::FreeUiLocked()) {
        LOG_WARNING(Render_Vulkan,
                    "FEAT-SGT-079 free10: bisect switches: SHADGT_RECORDER_B_FREE_TURN={} (draws keep the "
                    "turn: jobs recorded in job order), SHADGT_RECORDER_B_FREE_UI={} (draws into a display "
                    "buffer or a UI proxy, or with DLSS asked, keep `mutex` from their start)",
                    L::FreeKeepsTurn() ? 1 : 0, L::FreeUiLocked() ? 1 : 0);
    }
}

// FEAT-SGT-079 (free4): the level of this thread's job; an item with no number (the second owner's
// end item) takes the highest job taken.
static u32 FreeLevelHere() {
    const u64 job = AmdGpu::DrawPipe::JobNumber();
    return Native::LockTime::FreeLevelOf(job != 0 ? job : AmdGpu::DrawPipe::JobsTaken());
}

bool NativeRenderer::FreeRoutesRuns() const {
    // FEAT-SGT-079 (free4): the second owner's job runs out of turn: it writes nothing on the main ring.
    return Native::LockTime::g_free_allowed.load(std::memory_order_relaxed) &&
           AmdGpu::Liverpool::OnSecondRecorder() &&
           FreeLevelHere() >= 2;
}

void NativeRenderer::FreeAskRun() {
    // FEAT-SGT-079 (free4): under order_mutex. The first owner opens it at its next job boundary,
    // or at once if it waits for work.
    free_run_asks.fetch_add(1, std::memory_order_relaxed);
    if (!free_run_wanted.exchange(true, std::memory_order_acq_rel)) AmdGpu::DrawPipe::AskFirstOwner();
}

void NativeRenderer::FreeFirstCall() {
    if (!free_run_wanted.exchange(false, std::memory_order_acq_rel)) return;
    free_run_opened.fetch_add(1, std::memory_order_relaxed);
    Native::LockTime::Lock lock{mutex, Native::LockTime::SiteLists}; // as at a hand-over (mutex, then order_mutex)
    OpenRunForSecond();
}

void NativeRenderer::FreeSpaceWait() {
    // FEAT-SGT-079 (free4): a ring's producer waited 100 ms for space. If it is the second owner and
    // its lists wait for a run the first owner has not opened (it may wait for `mutex` this thread
    // holds), it opens the run itself: the main ring then has two writers for a moment (a risk
    // taken over a hang). Counted; the level falls back to 1 (logged once by FreeFrame).
    NativeRenderer* self = free_renderer;
    if (!self || !AmdGpu::Liverpool::OnSecondRecorder() || !self->free_run_wanted.load(std::memory_order_acquire)) {
        return;
    }
    std::unique_lock lock{self->order_mutex, std::try_to_lock};
    if (!lock.owns_lock()) return;
    if (!self->order_run_open && !self->order_shutdown && self->r.scheduler.CommandThreadRing()) {
        self->OpenMergedRunLocked();
        self->free_run_last_resort.fetch_add(1, std::memory_order_relaxed);
        Native::LockTime::FreeFallback(3);
    }
}

void NativeRenderer::LeaveToOwner(bool second) {
    // FEAT-SGT-079 (free4): at level 2 or 3 the two owners' hand-overs can run at once (and beside
    // the other owner's draws): each takes `mutex` for the whole of it.
    std::optional<Native::LockTime::Lock> free_hold;
    if (FreeLevelHere() >= 2) {
        FreeThreadGasp(); // FEAT-SGT-079 (free5): both recorders, at FREE=2 too
        free_hold.emplace(mutex, Native::LockTime::SiteLists);
    }
    // FEAT-SGT-079 (SHADGT_RECORDER_B_QUEUE=1): the first owner's own leave item, on its thread.
    const bool queue_leave = second && RecorderBMode() != 0 && r.liverpool->SecondQueueOn();
    if (queue_leave) {
        if (!b_record_context && RecorderBOn() && !ParallelRecordingRequested() &&
            !SnapshotLease::Requested()) {
            MakeSecondContext();
        }
        if (!second_watches_set) {
            second_watches_set = true;
            static const bool locks_line = [] {
                const char* env = std::getenv("SHADGT_RECORDER_B_LOCKS");
                return env && env[0] == '1';
            }();
            if (CommandRing* main_ring = r.scheduler.CommandThreadRing(); main_ring && locks_line) {
                main_ring->SetEmitWatch(&CountSecondEmit);
                r.scheduler.submit_watch = &CountSecondSubmit;
            }
            // FEAT-SGT-079 (free4): FREE=3 configured: the watch that makes a free draw take `mutex`.
            if (CommandRing* main_ring = r.scheduler.CommandThreadRing();
                main_ring && Native::LockTime::FreeConfigured() == 3) {
                g_free_main_emit_counts = locks_line;
                main_ring->SetEmitWatch(&FreeMainEmit);
            }
        }
    }
    if (Downstream()) {
        // FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=1): this thread ends its own list; no turn is
        // handed over. The second owner's lists go into a run this thread opens.
        if (RecorderBMode() == 0) return;
        if (EndOwnList(1)) {
            ++own_leaves[second];
        } else {
            ++own_refused;
        }
        if (second && queue_leave && b_record_context) OpenRunForSecond(); // even when held back
        return;
    }
    RecordContext* want = second ? b_record_context.get() : &main_record_context;
    if (!want || want == current_context || RecorderBMode() == 0) {
        return; // the second context is made by the deal, at its first draw
    }
    if (LeaveContext(*want, 1)) {
        ++own_leaves[second];
    } else {
        ++own_refused;
    }
    // The second owner's lists go into a run this thread opened: it writes no run of its own.
    if (queue_leave && MergeFollowOn() && current_context == b_record_context.get()) {
        static const bool downstream = [] {
            const char* env = std::getenv("SHADGT_RECORDER_B_RING");
            return env && env[0] == '3';
        }();
        if (downstream) OpenRunForSecond();
    }
}

NativeRenderer::RecordContext* NativeRenderer::DealtContext() {
    // FEAT-SGT-079 (free52): a work dealt past the first owner goes to the context of the owner its tag names
    // (bits 3-7, owners 2 on); with two owners, or with no such context, the second's.
    if (const u32 owner = AmdGpu::Liverpool::OwnerOfTag(AmdGpu::Liverpool::ChunkTag()); owner >= 2) {
        if (RecordContext* own = OwnContext(owner)) return own;
    }
    return b_record_context.get();
}

bool NativeRenderer::SecondOwnerHere() const {
    return AmdGpu::Liverpool::OnSecondRecorder() && r.liverpool->SecondQueueOn();
}

void NativeRenderer::CountSecondEmit() {
    if (AmdGpu::Liverpool::OnSecondRecorder()) second_main_emits.fetch_add(1, std::memory_order_relaxed);
}

void NativeRenderer::CountSecondSubmit() {
    if (AmdGpu::Liverpool::OnSecondRecorder()) second_main_submits.fetch_add(1, std::memory_order_relaxed);
}

void NativeRenderer::MakeSecondContext() {
    Native::LockTime::Lock lock{mutex, Native::LockTime::SiteOther}; // FEAT-SGT-079 (LOCKTIME)
    if (b_record_context) return;
    const u32 chunk = RecorderBChunk();
    // FEAT-SGT-079 (free52, SHADGT_RECORDER_COUNT=3): every other owner's context, made with the second's and
    // before it is published (a thread that sees b_record_context sees them).
    for (u32 k = 2; k < std::min<u32>(AmdGpu::DrawPipe::OwnerCount(), ContextsMax); ++k) {
        more_contexts[k] = std::make_unique<RecordContext>();
        more_contexts[k]->index = u8(k);
    }
    auto second = std::make_unique<RecordContext>();
    second->index = 1;
    b_record_context = std::move(second);
    LOG_WARNING(Render_Vulkan, "FEAT-SGT-079: {} are recorded in a second context{}",
                chunk != 0 ? fmt::format("chunks of {} draws inside passes", chunk)
                           : std::string{"runs of passes"},
                RecorderBOwnRing() ? ", through its own command ring" : "");
}

bool NativeRenderer::LeaveContext(RecordContext& want, u32 place) {
    NoteTurnWord(false); // FEAT-SGT-079
    RecordContext& from = *current_context.load(std::memory_order_relaxed);
    // FEAT-SGT-079: the list published here is the turn holder's, whichever thread asks.
    struct CtxSwap {
        RecordContext* saved = t_ctx;
        explicit CtxSwap(RecordContext* turn) {
            if (saved) t_ctx = turn;
        }
        ~CtxSwap() {
            if (saved) t_ctx = saved;
        }
    } ctx_swap{&from};
    // HUD lists open without a main list run at the main list's next splice: the hand-over
    // waits for it.
    if (!from.stream.list && (from.hud_stream.list || from.hud_black_stream.list)) {
        return false;
    }
    if (from.stream.list) {
        // A hand-over's list never grows to the length at which ChunkFlushCheck feeds an idle
        // GPU, so the hand-over feeds it by the same rule (PERF-SGT-450).
        b_deal.unfed += u32(from.stream.commands);
        order_place = place;
        Splice();
        order_place = 0;
        if (const u32 feed_min = FeedGpuMin(); feed_min != 0 && b_deal.unfed >= feed_min) {
            // FEAT-SGT-079: not by the second owner, which does not submit: `unfed` stays, and
            // the first owner's next hand-over feeds the GPU by the same rule.
            const u64 tick = SecondOwnerHere() ? (second_feeds_left.fetch_add(1, std::memory_order_relaxed), 0)
                                               : r.scheduler.CurrentTick();
            if (tick > 1 && r.scheduler.IsFree(tick - 1)) {
                GateNote(GateSite::Submit); // FEAT-SGT-079
                r.scheduler.Flush();
                b_deal.unfed = 0;
            }
        }
    }
    DrainBinder(); // no bind job still reads the context being left
    if (retires_held) device->RotateRetires(); // FEAT-SGT-079: the chunk left is published
    if (ChunkGateWanted()) ChunkGateClose(RecorderBOn());
    NoteTurnWord(true); // FEAT-SGT-079
    current_context.store(&want, std::memory_order_release);
    ReportHandOver();
    // The context taken up last recorded several passes ago: its targets are looked up again.
    want.targets_memo.valid = false;
    return true;
}

void NativeRenderer::ReportHandOver() {
    static const bool locks_line = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_LOCKS");
        return env && env[0] == '1';
    }();
    if (locks_line) {
        const auto now = std::chrono::steady_clock::now();
        if (now - locks_reported >= std::chrono::seconds{10}) {
            if (locks_reported != std::chrono::steady_clock::time_point{}) {
                const auto take = [](std::atomic<u64>& v) { return v.exchange(0, std::memory_order_relaxed); };
                LOG_WARNING(Render_Vulkan,
                            "FEAT-SGT-079 leaf locks in 10 s: mirror candidates taken {} times, found held "
                            "{}; stencil owners taken {} times, found held {}; write books taken {} "
                            "times, found held {}",
                            take(mirror_queue_mutex.taken), take(mirror_queue_mutex.contended),
                            take(stencil_owners_mutex.taken), take(stencil_owners_mutex.contended),
                            take(write_books_mutex.taken), take(write_books_mutex.contended));
                if (StopRuleOn()) {
                    LOG_WARNING(Render_Vulkan,
                                "FEAT-SGT-079 stop rule in 10 s: asked {} times, waited {}, both asked "
                                "at once {}, gave up after 2 s {}, parked at a work's start {}, write sorts "
                                "that did not ask {}; by site: make region {}, write sort {}, drop mirrors "
                                "{}, drop regions {}, per-frame drops {}, pending mirrors {}, eviction {}, "
                                "page copies {}, yielded to the other {}",
                                take(stop_requests), take(stop_waits), take(stop_collisions),
                                take(stop_gave_up), take(stop_parks), take(stop_sort_skipped),
                                take(stop_site_requests[0]), take(stop_site_requests[1]),
                                take(stop_site_requests[2]), take(stop_site_requests[3]),
                                take(stop_site_requests[4]), take(stop_site_requests[5]),
                                take(stop_site_requests[6]), take(stop_site_requests[7]),
                                take(stop_yields));
                }
                if (r.liverpool->SecondQueueOn()) {
                    u64 opens = 0;
                    {
                        std::scoped_lock order_lock{order_mutex};
                        opens = std::exchange(second_run_opens, 0);
                    }
                    LOG_WARNING(Render_Vulkan,
                                "FEAT-SGT-079 main ring in 10 s: emits by the second thread {}, submits by "
                                "the second thread {}; runs the second thread still opened {}; submits it "
                                "left to the first owner {}, GPU feeds {}",
                                take(second_main_emits), take(second_main_submits), opens,
                                take(second_flushes_left), take(second_feeds_left));
                    if (Gate() != 0) ReportGate(); // FEAT-SGT-079
                    if (ahead_books) ReportAhead(); // FEAT-SGT-079
                }
                if (map_count) ReportMap(); // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1)
            }
            locks_reported = now;
        }
    }
    if (PerThreadCtxOn() && Native::LockTime::Timed()) { // free32: its counts are kept only with LOCKTIME=1
        const auto now = std::chrono::steady_clock::now();
        if (now - ctx_reported >= std::chrono::seconds{10}) {
            if (ctx_reported != std::chrono::steady_clock::time_point{}) {
                const auto take = [](std::atomic<u64>& v) { return v.exchange(0, std::memory_order_relaxed); };
                LOG_WARNING(Render_Vulkan,
                            "FEAT-SGT-079 context per thread in 10 s: set at {} works; the thread's context "
                            "differed from the turn: at the deal {}, at a list's start {}, at a list's end "
                            "{}, at a job stamp {}",
                            take(ctx_sets), take(ctx_differs[0]), take(ctx_differs[1]),
                            take(ctx_differs[2]), take(ctx_differs[3]));
            }
            ctx_reported = now;
        }
    }
    if (locks_line && Downstream()) ReportDownstream(); // FEAT-SGT-079
}

bool NativeRenderer::SecondRecorderMayTake() {
    // The deal's own conditions, read by the recorder while the second thread is parked.
    if (RecorderBMode() == 0 || !RecorderBOn() || ParallelRecordingRequested() ||
        SnapshotLease::Requested()) {
        return false;
    }
    NoteTurnWord(false); // FEAT-SGT-079
    if (current_context != &main_record_context) {
        return true; // no hand-over to refuse
    }
    const RecordContext& from = main_record_context;
    return from.stream.list || !(from.hud_stream.list || from.hud_black_stream.list);
}

u8 NativeRenderer::ResolveGate() {
    static const u8 wanted = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_GATE2");
        return env && (env[0] == '1' || env[0] == '2') ? u8(env[0] - '0') : u8{0};
    }();
    if (wanted == 0) {
        gate_mode.store(0, std::memory_order_relaxed);
        return 0;
    }
    const char* why = nullptr;
    if (!PerThreadCtxOn()) {
        why = "it needs SHADGT_RECORDER_B_QUEUE=1 with SHADGT_RECORDER_B_CTX=1";
    } else if (!t_ctx) {
        // Decided on a recorder thread once it records with its own context; a numbered job with
        // none and no queue mode means none will.
        if (!r.liverpool || r.liverpool->SecondQueueOn() || AmdGpu::DrawPipe::JobNumber() == 0) {
            return 0;
        }
        why = "it needs SHADGT_RECORDER_B_QUEUE=1 (on, with its switches)";
    } else if (!r.liverpool || !r.liverpool->SecondQueueOn()) {
        why = "it needs SHADGT_RECORDER_B_QUEUE=1 (on, with its switches)";
    }
    u8 expected = 0xff;
    if (gate_mode.compare_exchange_strong(expected, why ? u8{0} : wanted)) {
        if (why) {
            LOG_WARNING(Render_Vulkan, "FEAT-SGT-079: SHADGT_RECORDER_B_GATE2 is off: {}", why);
        } else {
            LOG_WARNING(Render_Vulkan, "FEAT-SGT-079: content work checked against job order ({}); "
                                       "10 s content gate line with SHADGT_RECORDER_B_LOCKS=1",
                        wanted == 2 ? "in use: write-backs per context, lists ended before another "
                                      "owner's jobs"
                                    : "counted only");
        }
    }
    return gate_mode.load(std::memory_order_relaxed);
}

bool NativeRenderer::InFront(u64 job) const {
    using Pipe = AmdGpu::DrawPipe;
    const u32 me = OwnerHere();
    for (u32 owner = 0; owner < Pipe::OwnerCount(); ++owner) {
        if (owner != me && Pipe::OwnerMark(owner) < Pipe::OwnerJobsBefore(owner, job)) {
            return false;
        }
    }
    return true;
}

bool NativeRenderer::SpansOtherOwner(u64 first, u64 job) const {
    using Pipe = AmdGpu::DrawPipe;
    if (first == 0 || job <= first || job - first >= Pipe::JobBooksWindow() / 2) {
        return false; // no number, or books that no longer hold the first job
    }
    const u32 me = OwnerHere();
    for (u32 owner = 0; owner < Pipe::OwnerCount(); ++owner) {
        if (owner != me && Pipe::OwnerJobsBefore(owner, job) != Pipe::OwnerJobsBefore(owner, first)) {
            return true;
        }
    }
    return false;
}

void NativeRenderer::GateNoteSlow(GateSite site) {
    if (Gate() == 0) {
        return;
    }
    using Pipe = AmdGpu::DrawPipe;
    GateCheck& g = gate_check;
    const size_t at = size_t(site);
    g.reached[at].fetch_add(1, std::memory_order_relaxed);
    // Work with no job (idle hook, urgent work, leave and end items, other threads) runs while
    // every recorder is between works: in place.
    const u64 job = t_ctx && !Pipe::JobItem() ? Pipe::JobNumber() : 0;
    if (job == 0) {
        g.no_job.fetch_add(1, std::memory_order_relaxed);
        g.in_place.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (InFront(job)) {
        g.in_place.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // Behind another owner: the rule waits at the work's start until in front. That keeps the
    // work's place in job order; mid-work, under `mutex`, it can only be counted.
    g.would.fetch_add(1, std::memory_order_relaxed);
    g.behind[at].fetch_add(1, std::memory_order_relaxed);
}

void NativeRenderer::GateNoteOwn(GateSite site, bool differs, u64 acted) {
    GateCheck& g = gate_check;
    const size_t at = size_t(site);
    g.reached[at].fetch_add(1, std::memory_order_relaxed);
    if (differs) { // today's place is not the rule's
        g.would.fetch_add(1, std::memory_order_relaxed);
        g.differs.fetch_add(1, std::memory_order_relaxed);
        g.behind[at].fetch_add(1, std::memory_order_relaxed);
    } else {
        g.in_place.fetch_add(1, std::memory_order_relaxed);
    }
    g.closed.fetch_add(acted, std::memory_order_relaxed);
}

void NativeRenderer::GateSpan(const Stream& s, u64 number) {
    if (Gate() == 0 || !t_ctx) {
        return;
    }
    GateCheck& g = gate_check;
    const size_t at = size_t(GateSite::Span);
    g.reached[at].fetch_add(1, std::memory_order_relaxed);
    if (SpansOtherOwner(s.job_first, number)) {
        // Replayed by its first job, the list would run wholly before the other owner's jobs.
        g.would.fetch_add(1, std::memory_order_relaxed);
        g.differs.fetch_add(1, std::memory_order_relaxed);
        g.behind[at].fetch_add(1, std::memory_order_relaxed);
    }
}

void NativeRenderer::GateWorkStart() {
    if (gate_mode.load(std::memory_order_relaxed) != 2 || !t_ctx) {
        return;
    }
    using Pipe = AmdGpu::DrawPipe;
    const u64 job = Pipe::JobItem() ? 0 : Pipe::JobNumber();
    const Stream& s = Ctx().stream;
    if (job == 0 || !s.list || job == s.job_last || !SpansOtherOwner(s.job_first, job)) {
        return;
    }
    // FEAT-SGT-079 (R1): this owner's own list ends before another owner's jobs; this work's
    // job begins the next one, which the command thread places after them.
    gate_check.closed.fetch_add(1, std::memory_order_relaxed);
    Native::LockTime::PreambleTake(Native::LockTime::PreGateSplice); // FEAT-SGT-079 (free50): an early draw's list end
    Splice();
}

namespace {
// FEAT-SGT-079 (SHADGT_RECORDER_B_AHEAD books): the job and run a recorder thread counts for.
struct AheadThread {
    u64 job = 0, run = 0, job_sites = 0, run_sites = 0;
    bool job_counted = false, run_counted = false;
};
thread_local AheadThread t_ahead;
} // namespace

bool NativeRenderer::AheadBooksWanted() {
    static const bool on = [] {
        const char* locks = std::getenv("SHADGT_RECORDER_B_LOCKS");
        const char* queue = std::getenv("SHADGT_RECORDER_B_QUEUE");
        return locks && locks[0] == '1' && queue && queue[0] == '1';
    }();
    return on;
}

void NativeRenderer::AheadNote(u32 site) {
    // FEAT-SGT-079: sites a recorder running ahead could not know before it reaches them.
    constexpr u64 Unpredictable =
        (u64{1} << u32(GateSite::Sources)) | (u64{1} << u32(GateSite::Rewrite)) |
        (u64{1} << u32(GateSite::RegionPages)) | (u64{1} << u32(GateSite::MirrorPages)) |
        (u64{1} << u32(GateSite::MakeRegion)) | (u64{1} << u32(GateSite::ClearedMeta)) |
        (u64{1} << AheadUploads); // targets made: printed apart (counted at every bind that frame)
    using Pipe = AmdGpu::DrawPipe;
    if (site == u32(GateSite::Images) || !t_ctx) {
        return; // the Images site is split by its caller (uploads, init)
    }
    const u64 job = Pipe::JobItem() ? 0 : Pipe::JobNumber();
    if (job == 0) {
        return;
    }
    AheadCheck& c = ahead_check;
    const auto add = [](std::atomic<u64>& v) { v.fetch_add(1, std::memory_order_relaxed); };
    AheadThread& t = t_ahead;
    if (job != t.job) {
        // The job before on this thread is done: count it clean when no unpredictable site came.
        if (t.job_counted && (t.job_sites & Unpredictable) == 0) add(c.clean_jobs);
        t.job = job;
        t.job_sites = 0;
        t.job_counted = Pipe::JobAheadOf(job) != 0;
        if (t.job_counted) {
            add(c.seen_jobs);
            if (const u64 run = Pipe::JobInfoOf(job) >> 8; run != t.run || !t.run_counted) {
                if (t.run_counted && (t.run_sites & Unpredictable) == 0) add(c.clean_runs);
                t.run = run;
                t.run_sites = 0;
                t.run_counted = true;
                add(c.seen_runs);
            }
        }
    }
    if (!t.job_counted || site >= AheadSites) {
        return;
    }
    const u64 bit = u64{1} << site;
    if ((t.job_sites & bit) == 0) {
        t.job_sites |= bit;
        add(c.jobs[site]);
    }
    if ((t.run_sites & bit) == 0) {
        t.run_sites |= bit;
        add(c.runs[site]);
    }
}

void NativeRenderer::AheadWorkStart(bool display) {
    if (!ahead_books) {
        return;
    }
    Native::LockTime::PreambleTake(Native::LockTime::PreAheadBooks); // FEAT-SGT-079 (free50): shared books
    // FEAT-SGT-079: AheadSites itself only enters the job; the waits known at the start follow.
    AheadNote(AheadSites);
    if (!t_ahead.job_counted) {
        return;
    }
    if (display) AheadNote(AheadDisplay);
    bool mirrors = false;
    {
        std::scoped_lock lock{mirror_queue_mutex.m}; // not counted in the leaf-lock line
        mirrors = !pending_mirrors.empty();
    }
    if (mirrors) AheadNote(AheadMirrorsPending);
    if (occlusion && OcclusionSeqLevel() < 2 && occlusion->book.IsOpen()) AheadNote(AheadQueryOpen); // free59
    if (temporal.hud_batch_open) AheadNote(AheadHudOpen);
}

void NativeRenderer::ReportAhead() {
    const auto take = [](std::atomic<u64>& v) { return v.exchange(0, std::memory_order_relaxed); };
    const AmdGpu::DrawPipe::AheadBooks b = AmdGpu::DrawPipe::TakeAheadBooks();
    AheadCheck& c = ahead_check;
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-079 ahead in 10 s: {} jobs queued: {} pass-first draws, {} dispatches, {} other "
                "serial jobs, {} draws after their anchor; {} jobs in {} runs could start before other "
                "owners' jobs; queued between anchor and run start (upper bound) {} in all, {} at most, "
                "runs by them 1-15 {}, 16-47 {}, 48+ {}; anchors: pass first {}, dispatch {}, other {}; "
                "at the run's start on its recorder, {} runs: not done yet {} in all, {} at most, none {}, "
                "1-15 {}, 16-47 {}, 48+ {}",
                b.jobs, b.pass_first, b.dispatches, b.other_serial, b.after_anchor, b.could_jobs,
                b.could_runs, b.available, b.available_max, b.available_hist[0], b.available_hist[1],
                b.available_hist[2], b.anchor_kind[0], b.anchor_kind[1], b.anchor_kind[2],
                b.remaining_runs, b.remaining, b.remaining_max, b.remaining_none, b.remaining_hist[0],
                b.remaining_hist[1], b.remaining_hist[2]);
    const auto site = [&](u32 s) { return fmt::format("{}/{}", take(c.jobs[s]), take(c.runs[s])); };
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-079 ahead in 10 s (jobs/runs): recorded {}/{}, none unpredictable {}/{}; "
                "unpredictable: source copies {}, rewrites {}, uploads {}, cleared meta {}, region pages {}, "
                "mirror pages {}, make region {}; targets bound the frame they were made {}; known at the "
                "start: display {}, mirrors pending {}, query open {}, HUD batch open {}; image init {}; "
                "others: write-backs {}, write-backs before {}, mirrors made {}, submits {}, HUD batch "
                "closed {}, spans {}",
                take(c.seen_jobs), take(c.seen_runs), take(c.clean_jobs), take(c.clean_runs),
                site(u32(GateSite::Sources)), site(u32(GateSite::Rewrite)), site(AheadUploads),
                site(u32(GateSite::ClearedMeta)), site(u32(GateSite::RegionPages)),
                site(u32(GateSite::MirrorPages)), site(u32(GateSite::MakeRegion)), site(AheadTargetMade),
                site(AheadDisplay), site(AheadMirrorsPending), site(AheadQueryOpen), site(AheadHudOpen),
                site(AheadImageInit), site(u32(GateSite::Writebacks)), site(u32(GateSite::WritebacksBefore)),
                site(u32(GateSite::Mirrors)), site(u32(GateSite::Submit)), site(u32(GateSite::HudBatch)),
                site(u32(GateSite::Span)));
}

void NativeRenderer::TagWritebackSlow(const Native::ImageEntry* entry, bool deferred) {
    using Pipe = AmdGpu::DrawPipe;
    const u64 job = t_ctx && !Pipe::JobItem() ? Pipe::JobNumber() : 0;
    writeback_tags.insert_or_assign(entry,
                                    WritebackTag{job, u8(t_ctx ? ContextIndex() + 1 : 0), deferred});
}

u32 NativeRenderer::OwnerHere() {
    return RecorderSlotHere(); // FEAT-SGT-079 (free52): by index (the second: 1, as before)
}

void NativeRenderer::EraseQueuedWriteback(const Native::ImageEntry* entry) {
    std::erase(writebacks, entry);
    std::erase(main_record_context.writebacks, entry);
    if (b_record_context) std::erase(b_record_context->writebacks, entry);
    for (auto& c : more_contexts) { // free52
        if (c) std::erase(c->writebacks, entry);
    }
    writeback_tags.erase(entry);
}

void NativeRenderer::GateWritebacks(std::vector<Native::ImageEntry*>& held) {
    const u8 mode = Gate();
    if (mode == 0) {
        return;
    }
    RecordContext& list_ctx = Ctx(); // the context whose list this flush records into, on any thread
    if (mode == 2) { // this context's own queue is flushed here, with the shared one
        for (auto* entry : list_ctx.writebacks) {
            if (std::ranges::find(writebacks, entry) == writebacks.end()) writebacks.push_back(entry);
        }
        list_ctx.writebacks.clear();
    }
    if (writebacks.empty()) {
        return;
    }
    using Pipe = AmdGpu::DrawPipe;
    const u64 job = t_ctx && !Pipe::JobItem() ? Pipe::JobNumber() : 0;
    const u8 me = u8(ContextIndex() + 1);
    bool differs = false;
    // Another context's picture (today's shared queue) or one drawn by a later job: not this
    // list's. With the gate in use the later ones stay queued for a flush at their job or after.
    std::erase_if(writebacks, [&](Native::ImageEntry* entry) {
        const auto it = writeback_tags.find(entry);
        if (it == writeback_tags.end()) return false;
        const bool other = !it->second.deferred && it->second.owner != 0 && it->second.owner != me;
        const bool later = job != 0 && it->second.job > job;
        if (!other && !later) return false;
        differs = true;
        if (mode < 2 || !later) return false;
        held.push_back(entry);
        return true;
    });
    // With queues per context, another context's queue left full at this flush would have gone
    // here with today's shared queue (each list end empties its own).
    if (mode == 2) {
        const auto left_full = [&](const RecordContext* ctx) {
            return ctx && ctx != &list_ctx && !ctx->writebacks.empty();
        };
        differs |= left_full(&main_record_context) || left_full(b_record_context.get());
        for (auto& c : more_contexts) differs |= left_full(c.get()); // free52
    }
    GateNoteOwn(GateSite::Writebacks, differs, held.size());
}

void NativeRenderer::GateListEnd() {
    // R3 in turn: every list end sends what its context queued, as today's shared queue did.
    if (!Ctx().writebacks.empty()) {
        gate_check.would.fetch_add(1, std::memory_order_relaxed);
        gate_check.differs.fetch_add(1, std::memory_order_relaxed);
        gate_check.behind[size_t(GateSite::Writebacks)].fetch_add(1, std::memory_order_relaxed);
    }
}

void NativeRenderer::ReportGate() {
    static constexpr std::array<const char*, GateSites> names{
        "write-backs flushed", "write-backs before a write", "pending mirrors", "image inits and uploads",
        "region page copies", "mirror page copies", "regions made", "cleared metadata", "picture rewrites",
        "source copies", "submits", "HUD batches closed", "list extensions"};
    const auto take = [](std::atomic<u64>& v) { return v.exchange(0, std::memory_order_relaxed); };
    GateCheck& g = gate_check;
    std::string sites;
    u64 total = 0;
    for (size_t at = 0; at < GateSites; ++at) {
        const u64 reached = take(g.reached[at]), behind = take(g.behind[at]);
        if (at != size_t(GateSite::Span)) total += reached;
        sites += fmt::format("{}{} {}/{}", at ? ", " : "", names[at], reached, behind);
    }
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-079 content gate in 10 s: content work {} (by site: reached/not in place: {}), "
                "in place {}, would close {}, position differs from today {}, closed by the rule {}; "
                "with no job {}",
                total, sites, take(g.in_place), take(g.would), take(g.differs), take(g.closed),
                take(g.no_job));
}

bool NativeRenderer::StopRuleOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_STOP");
        return env && env[0] == '1' && PerThreadCtxOn();
    }();
    return on;
}

// FEAT-SGT-079 (free9): the stop rule's recorder index: the recorder's slot (0 the first, 1 the
// second, ...; UseRecorderSlot), the last index shared past kStopRecorders.
u32 NativeRenderer::StopIndex() {
    return std::min<u32>(t_recorder_slot, kStopRecorders - 1);
}

NativeRenderer::TurnWork::TurnWork(NativeRenderer& renderer) : n{renderer}, on{StopRuleOn()} {
    if (!on || t_work_depth++ != 0) {
        return;
    }
    me = StopIndex(); // free9
    Native::LockTime::t_free_waiting = &n.turn_free_waiting[me]; // FEAT-SGT-079 (free8)
    // free9: any other recorder asking (N-shaped).
    const auto others_ask = [&] {
        for (u32 o = 0; o < kStopRecorders; ++o) {
            if (o != me && n.turn_stop_from[o].load() != 0) return true;
        }
        return false;
    };
    for (;;) {
        // In a work first, then the test: the asker sets its flag first, then tests this one.
        n.turn_in_work[me].store(1);
        if (!others_ask()) {
            return;
        }
        n.turn_in_work[me].store(0);
        n.stop_parks.fetch_add(1, std::memory_order_relaxed);
        Native::LockTime::WaitScope stop_time{Native::LockTime::StopWait}; // FEAT-SGT-079 (LOCKTIME)
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
        while (others_ask()) {
            if (std::chrono::steady_clock::now() > deadline) {
                n.stop_gave_up.fetch_add(1, std::memory_order_relaxed); n.phase_stop_gave_up.fetch_add(1, std::memory_order_relaxed); // free8
                n.turn_in_work[me].store(1);
                return;
            }
            std::this_thread::yield();
        }
    }
}

NativeRenderer::TurnWork::~TurnWork() {
    if (on && --t_work_depth == 0) {
        n.turn_in_work[me].store(0);
        Native::LockTime::t_free_waiting = nullptr; // FEAT-SGT-079 (free8)
    }
}

NativeRenderer::TurnStop::TurnStop(NativeRenderer& renderer, u32 site)
    : n{renderer}, on{StopRuleOn() && t_ctx != nullptr} { // recorder threads only
    if (!on || t_stop_depth++ != 0) {
        return;
    }
    // FEAT-SGT-079 (free8): a draw without `mutex` takes it before it asks (`mutex`, then the
    // stop): an asker always holds `mutex` to its stop's end, so a draw of the other recorder
    // waiting for `mutex` is at rest for it (at_rest below), and two askers never wait on each other.
    Native::LockTime::FreeTake(Native::LockTime::FreeMapWrite);
    me = StopIndex(); // free9
    n.stop_requests.fetch_add(1, std::memory_order_relaxed);
    n.stop_site_requests[site & 7].fetch_add(1, std::memory_order_relaxed);
    seen_generation = n.buffer_generation + UnmarkedReleases(); // FEAT-SGT-079 (free47)
    seen_hard_generation = n.buffer_hard_generation;
    seen_unmap_generation = n.unmap_generation.load();
    const u32 mine = me + 1;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
    const auto give_up = [&] {
        n.stop_gave_up.fetch_add(1, std::memory_order_relaxed); n.phase_stop_gave_up.fetch_add(1, std::memory_order_relaxed); // free8
        disturbed = true;
        ++t_stop_disturbed;
    };
    // FEAT-SGT-079: one compare-and-swap decides who holds the stop. One that finds the other
    // holding it (both asked at once) gives "go" and waits for the clear, then asks again.
    for (bool yielded = false;;) {
        u32 holder = 0;
        if (n.stop_holder.compare_exchange_strong(holder, mine)) {
            held = true;
            break;
        }
        if (holder == mine) {
            break; // (not reached: a thread's nested requests do not get here)
        }
        n.stop_collisions.fetch_add(1, std::memory_order_relaxed);
        if (!yielded) {
            yielded = true;
            n.stop_yields.fetch_add(1, std::memory_order_relaxed);
            disturbed = true;
            ++t_stop_disturbed;
        }
        n.turn_yielded[me].store(1); // "go": this one is before any lock
        bool late = false;
        Native::LockTime::WaitScope stop_time{Native::LockTime::StopWait}; // FEAT-SGT-079 (LOCKTIME)
        for (u32 h = n.stop_holder.load(); h != 0 && h != mine; h = n.stop_holder.load()) {
            if (std::chrono::steady_clock::now() > deadline) {
                late = true;
                break;
            }
            std::this_thread::yield();
        }
        n.turn_yielded[me].store(0);
        if (late) {
            give_up(); // proceeds without holding the stop
            return;
        }
    }
    if (!held) {
        return;
    }
    n.turn_stop_from[me].fetch_add(1);
    // Every other recorder is at rest: not in a work (parked at a work's start or between works),
    // or it gave "go" inside its own request.
    // free8: or it waits for `mutex` (this thread holds it to the stop's end: see above).
    // free9: N-shaped: each other recorder (StopIndex), not the one other.
    const auto at_rest = [&] {
        bool all = true;
        for (u32 o = 0; o < kStopRecorders && all; ++o) {
            if (o == me) continue;
            if (n.turn_free_waiting[o].load() != 0) {
                n.stop_free_waits.fetch_add(1, std::memory_order_relaxed);
                n.turn_passed_over[o].fetch_add(1, std::memory_order_seq_cst); // its draw binds again
                continue;
            }
            all = n.turn_in_work[o].load() == 0 || n.turn_yielded[o].load() != 0;
        }
        return all;
    };
    if (at_rest()) {
        return;
    }
    n.stop_waits.fetch_add(1, std::memory_order_relaxed);
    if (!disturbed) {
        disturbed = true;
        ++t_stop_disturbed;
    }
    Native::LockTime::WaitScope stop_time{Native::LockTime::StopWait}; // FEAT-SGT-079 (LOCKTIME)
    while (!at_rest()) {
        if (std::chrono::steady_clock::now() > deadline) {
            give_up(); // still the holder: cleared at the end as usual
            return;
        }
        std::this_thread::yield();
    }
}

NativeRenderer::TurnStop::~TurnStop() {
    if (on && --t_stop_depth == 0 && held) {
        n.turn_stop_from[me].fetch_sub(1);
        u32 holder = me + 1;
        n.stop_holder.compare_exchange_strong(holder, 0); // the "clear"
    }
}

bool NativeRenderer::TurnStop::Changed() const {
    return disturbed && (u64(n.buffer_generation) + UnmarkedReleases() != seen_generation || // free47
                         u64(n.buffer_hard_generation) != seen_hard_generation ||
                         n.unmap_generation.load() != seen_unmap_generation);
}

void NativeRenderer::RecorderBDeal(bool dispatch, const AmdGpu::Regs& regs) {
    if (RecorderBMode() == 0) {
        return;
    }
    // FEAT-SGT-079: when the deal is done, this thread records the work into the context that
    // holds the turn; from here on it reads that context from its own pointer.
    struct CtxSet {
        NativeRenderer& n;
        ~CtxSet() {
            if (!PerThreadCtxOn()) return;
            if (n.Downstream()) { // FEAT-SGT-079: the thread's own owner's context, never the turn
                const int owner = ThreadOwner();
                if (RecordContext* own = owner >= 0 ? n.OwnContext(u32(owner)) : nullptr) t_ctx = own;
                // FEAT-SGT-079 (free32): the 10 s line's count only with LOCKTIME=1 (a shared atomic a work otherwise).
                if (Native::LockTime::Timed()) n.ctx_sets.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            RecordContext* turn = n.current_context.load(std::memory_order_relaxed);
            t_ctx = turn;
            if (Native::LockTime::Timed()) n.ctx_sets.fetch_add(1, std::memory_order_relaxed); // free32
            RecordContext* expected = AmdGpu::Liverpool::OnSecondRecorder() && n.b_record_context
                                          ? n.b_record_context.get()
                                          : &n.main_record_context;
            if (turn != expected) n.ctx_differs[0].fetch_add(1, std::memory_order_relaxed);
        }
    } ctx_set{*this};
    // FEAT-SGT-079: with chunks dealt to two contexts, what one chunk gives up is freed only
    // after the chunk beside it was published (and at the latest two frames on).
    // FEAT-SGT-079 (free50, OPEN_EARLY): an early draw (no `mutex`) takes it at each step below that writes the
    // renderer's shared deal state; with DEAL_LEAN and a tag, once the frame's retire rotation is done, none.
    const auto shared_step = [](Native::LockTime::PreambleStep step) { Native::LockTime::PreambleTake(step); };
    if (RecorderBChunk() != 0 && (!std::atomic_ref<bool>{retires_held}.load(std::memory_order_acquire) ||
                                  std::atomic_ref<u64>{retire_rotated_frame}.load(std::memory_order_acquire) != frame)) {
        shared_step(Native::LockTime::PreDealRetires);
    }
    if (RecorderBChunk() != 0) {
        if (!retires_held) {
            retires_held = true;
            if (S3()) InstallRetireMarks(); // FEAT-SGT-079 (S3): before the hold, so nothing waits for rotations
            device->HoldRetires(true);
        }
        if (retire_rotated_frame != frame) {
            retire_rotated_frame = frame;
            if (S3()) {
                retire_marks.rotations_skipped.fetch_add(1, std::memory_order_relaxed);
            } else {
                device->RotateRetires();
            }
        }
    }
    if (ChunkGateWanted()) { // FEAT-SGT-079: the gate's books
        shared_step(Native::LockTime::PreDealGate); // free50
        auto& g = chunk_gate;
        ++g.works[current_context != &main_record_context];
        if (g.bound.size() >= ChunkGate::Cap || g.changes.size() >= ChunkGate::Cap ||
            g.pictures.size() >= ChunkGate::Cap) {
            ++g.overflows; // no hand-over for a long while (menus, loading): start afresh
            ChunkGateClose(g.on);
        }
    }
    RecordContext* want = &main_record_context;
    // Not with parallel recording (its lists are taken to be the command thread's ring's) nor
    // with snapshot leases (kept per context, released for the current one only).
    // FEAT-SGT-079 (free45, SHADGT_RECORDER_B_DEAL_LEAN=1; off by default): when the deal follows the command
    // thread's tag (_TAG=2 or 3) and the work has one, uncounted (LOCKTIME off), the owner is the tag's alone:
    // the register hash and this renderer's deal state (b_deal, chunk_tag_check.last_tag, written by every
    // recorder at every work, one line between their cores) are left alone. Untagged works keep the rule
    // (its count then from the last tagged-and-counted work: the rule is a fall-back there).
    static const bool deal_lean = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_DEAL_LEAN");
        const char* tag_env = std::getenv("SHADGT_RECORDER_B_TAG");
        return env && env[0] == '1' && tag_env && (tag_env[0] == '2' || tag_env[0] == '3');
    }();
    std::optional<bool> lean_second;
    if (deal_lean && RecorderBChunk() != 0 && !Native::LockTime::Timed()) {
        if (const u32 tag = AmdGpu::Liverpool::ChunkTag(); tag != 0) lean_second = (tag & 2) != 0;
    }
    if (lean_second && RecorderBOn() && !ParallelRecordingRequested() && !SnapshotLease::Requested()) {
        if (*lean_second) {
            if (!b_record_context) {
                shared_step(Native::LockTime::PreDealContext); // free50
                MakeSecondContext();
            }
            want = DealtContext(); // free52: the tag's owner (the second with two owners)
        }
    } else if (RecorderBOn() && !ParallelRecordingRequested() && !SnapshotLease::Requested()) {
        shared_step(Native::LockTime::PreDealRule); // free50: b_deal, chunk_tag_check
        u64 key = 1;
        if (!dispatch) {
            key = XXH3_64bits(&regs.color_buffers, sizeof(regs.color_buffers));
            key = XXH3_64bits_withSeed(&regs.depth_buffer, sizeof(regs.depth_buffer), key) | 2;
        }
        auto& d = b_deal;
        if (d.frame != frame) {
            d.frame = frame;
            d.pass = 0;
            d.key = key;
            d.index = 0;
        } else if (key != d.key) {
            ++d.pass;
            d.key = key;
            d.index = 0;
        } else {
            ++d.index;
        }
        const u32 chunk = RecorderBChunk();
        bool second = chunk != 0
                          ? !dispatch && d.index != 0 && ((d.index - 1) / chunk) % 2 == 1
                          : (d.pass / 4) % 2 == 1;
        static const int tag_mode = [] {
            const char* env = std::getenv("SHADGT_RECORDER_B_TAG");
            return env && env[0] >= '1' && env[0] <= '3' ? env[0] - '0' : 0;
        }();
        if (tag_mode != 0 && chunk != 0) { // the command thread's tag against this rule
            auto& t = chunk_tag_check;
            const u32 tag = AmdGpu::Liverpool::ChunkTag();
            // FEAT-SGT-079 (free32): the compares and the clock are for the 10 s line, kept only with LOCKTIME=1;
            // the owner the tag gives (_TAG=2, 3) is behaviour and stays.
            const bool counted = Native::LockTime::Timed();
            if (tag == 0) {
                if (counted) ++t.untagged;
            } else if (tag == t.last_tag) {
                // One job recorded in two parts (a draw recorded again for the game's own
                // anti-aliasing): the tag is the job's, the deal counted it twice.
                if (counted) ++t.repeats;
                if (tag_mode >= 2) second = (tag & 2) != 0;
            } else {
                if (counted) {
                    ++t.compared;
                    t.kind += ((tag & 4) != 0) != dispatch;
                    t.place += (tag >> 8) != std::min<u32>(u32(d.index), 0xffffff);
                    // FEAT-SGT-079 (free41): with the even deal the owner is no longer the alternation's.
                    static const bool even = [] {
                        const char* env = std::getenv("SHADGT_RECORDER_B_EVEN");
                        return env && (env[0] == '1' || env[0] == '2') && tag_mode >= 2;
                    }();
                    if (!even) t.owner += ((tag & 2) != 0) != second;
                }
                if (tag_mode >= 2) second = (tag & 2) != 0;
            }
            t.last_tag = tag;
            const auto now = counted ? std::chrono::steady_clock::now() : t.reported;
            if (now - t.reported >= std::chrono::seconds{10}) {
                if (t.reported != std::chrono::steady_clock::time_point{}) {
                    LOG_WARNING(Render_Vulkan,
                                "FEAT-SGT-079 tags in 10 s: {} works compared, owner differs {}, place in the "
                                "pass differs {}, draw/dispatch differs {}; {} without a tag, {} second parts of "
                                "one job{}; thread against context: {} draws of the second thread stayed in "
                                "the first context, {} lists opened by the recorder in the second context",
                                t.compared, t.owner, t.place, t.kind, t.untagged, t.repeats,
                                tag_mode >= 2 ? "; the deal follows the tag" : "",
                                t.second_thread_in_main, t.recorder_in_second);
                }
                t.reported = now;
                t.compared = t.untagged = t.owner = t.place = t.kind = t.repeats = 0;
                t.second_thread_in_main = t.recorder_in_second = 0;
            }
        }
        if (second) {
            if (!b_record_context) {
                MakeSecondContext();
            }
            want = DealtContext(); // free52: the tag's owner (the second with two owners)
        }
    }
    if (Downstream()) {
        // FEAT-SGT-079 (downstream): no hand-over inside a work; counted where the old one was made.
        const int owner = ThreadOwner();
        if (owner >= 0 && want != OwnContext(u32(owner))) {
            downstream_books.late_not_made.fetch_add(1, std::memory_order_relaxed);
        }
        return;
    }
    shared_step(Native::LockTime::PreDealLeave); // free50: the hand-over between contexts (not downstream)
    const bool on_second = AmdGpu::Liverpool::OnSecondRecorder();
    if (want == current_context) {
        chunk_tag_check.second_thread_in_main += on_second && want == &main_record_context;
        return;
    }
    const bool from_main = current_context == &main_record_context;
    if (!LeaveContext(*want, 2)) {
        chunk_tag_check.second_thread_in_main += on_second && from_main;
    }
}

void NativeRenderer::FreeBeginTake(u32 reason) {
    namespace L = Native::LockTime;
    if (!L::FreeStretchNow()) return;
    Native::LockTime::Count(L::g_free_phase.begin_take[std::min<u32>(reason, L::BeginReasons - 1)]);
    L::FreeTake(L::FreeNewList);
}

bool NativeRenderer::AcquireList(Stream& s, bool free_begin) {
    s.s6_made_seen = 0; // FEAT-SGT-079 (S6): a new list leaves its own init point
    s.s7_pointed.clear(); // FEAT-SGT-079 (S7): and its own upload points
    if (ContextIndex() != 0 && !AmdGpu::Liverpool::OnSecondRecorder()) { // FEAT-SGT-079
        ++chunk_tag_check.recorder_in_second;
    }
    // FEAT-SGT-079 (free27): only into the context of this thread's own recorder slot (a list begun in another
    // slot's context, the fallback when the turn was not its own, takes `mutex`).
    if (free_begin && ContextIndex() != RecorderSlotHere()) { // free52: by index (two owners: as before)
        FreeBeginTake(Native::LockTime::BeginOther);
        free_begin = false;
    }
    if (S3()) NoteListBegun(s); // FEAT-SGT-079 (S3): open from here, for retire marks
    // FEAT-SGT-079 (free27): without `mutex` only a context's own ring (one recorder each), once made.
    // free52: each owner's context has its own (owners 2 on: more_rings), so by index.
    if (free_begin && !OwnRingSlot(ContextIndex())) {
        FreeBeginTake(Native::LockTime::BeginRing);
        free_begin = false;
    }
    if (ContextIndex() != 0 && RecorderBOwnRing() && RingEnabled() &&
        r.scheduler.CommandThreadRing() && !Native::GpuCheckpoints::Requested() &&
        !Scheduler::ThreadRing()) { // FEAT-SGT-079
        std::unique_ptr<CommandRing>& own_ring = OwnRingSlot(ContextIndex()); // free52: b_ring for the second
        if (!own_ring) {
            own_ring = r.scheduler.NewWorkerRing();
            own_ring->PublishPerList();
            // FEAT-SGT-079 (views2, SHADGT_RECORDER_B_LOCKTIME=1): commands recorded in a job, counted
            if (Native::LockTime::Timed()) own_ring->SetEmitWatch(&Native::LockTime::NoteEmit);
        }
        if (auto* list = device->AcquireDeferredCommandList(own_ring.get())) {
            s.list = list;
            list->Begin();
            s.cmd = CmdBuf{own_ring.get(),
                           reinterpret_cast<const vk::CommandBuffer*>(list->NativeHandleSlot())};
            return free_begin;
        }
    }
    // The first context's lists through a ring of its own, once the second context exists.
    if (ContextIndex() == 0 && RecorderBOwnRingMode() >= 2 && b_record_context &&
        RecorderBOn() && RingEnabled() && r.scheduler.CommandThreadRing() &&
        !Native::GpuCheckpoints::Requested() && !Scheduler::ThreadRing() &&
        !ParallelRecordingRequested()) {
        if (!a_ring) {
            a_ring = r.scheduler.NewWorkerRing();
            a_ring->PublishPerList();
            if (Native::LockTime::Timed()) a_ring->SetEmitWatch(&Native::LockTime::NoteEmit); // FEAT-SGT-079 (views2)
            LOG_WARNING(Render_Vulkan, "FEAT-SGT-079: the first context records through its own command "
                                       "ring too; the main ring carries the order of the chunks");
        }
        if (auto* list = device->AcquireDeferredCommandList(a_ring.get())) {
            s.list = list;
            list->Begin();
            s.cmd = CmdBuf{a_ring.get(),
                           reinterpret_cast<const vk::CommandBuffer*>(list->NativeHandleSlot())};
            return free_begin;
        }
    }
    if (free_begin) FreeBeginTake(Native::LockTime::BeginRing); // FEAT-SGT-079 (free27): the shared paths
    const bool enabled = RingEnabled();
    static const bool logged = [enabled] {
        if (enabled && ParallelRecordingRequested())
            LOG_INFO(Render_Vulkan, "Native command ring {} while parallel recording is requested",
                     ParallelRingOn() ? "kept on (SHADGT_PARALLEL_RING=1)" : "disabled");
        return true;
    }();
    (void)logged;
    // ImageRegistry's optional checkpoint path records a raw Vulkan handle.
    // Keep that diagnostic on the direct path until it can enqueue its markers.
    if (enabled && (!ParallelRecordingRequested() || ParallelRingOn()) &&
        !Native::GpuCheckpoints::Requested() && !Scheduler::ThreadRing()) {
        if (CommandRing* ring = r.scheduler.CommandThreadRing()) {
            if (auto* list = device->AcquireDeferredCommandList(ring)) {
                ApplyRingPriority(true);
                s.list = list;
                list->Begin();
                s.cmd = CmdBuf{ring, reinterpret_cast<const vk::CommandBuffer*>(list->NativeHandleSlot())};
                return false;
            }
        }
    }
    ApplyRingPriority(false);
    s.list = device->AcquireCommandList(Native::Rhi::CommandListLevel::Secondary);
    s.list->Begin();
    s.cmd = CmdBuf{vk::CommandBuffer{Handle<VkCommandBuffer_T>(s.list->NativeHandle())}};
    return false;
}

void NativeRenderer::BeginAhead() {
    static const bool reuse = [] {
        const char* value = std::getenv("SHADGT_NATIVE_REUSE");
        return !(value && value[0] == '0');
    }();
    const bool intel = r.instance.IsIntel(), parallel = ParallelRecordingRequested();
    const bool worker = Scheduler::ThreadRing() != nullptr;
    if (!reuse || intel || parallel || worker) return;
    Native::LockTime::Lock lock{mutex, Native::LockTime::SiteOther}; // FEAT-SGT-079 (LOCKTIME)
    const bool ring_available = RingEnabled() && r.scheduler.CommandThreadRing() && !Native::GpuCheckpoints::Requested();
    if (Downstream()) downstream_books.closes.fetch_add(1, std::memory_order_relaxed); // FEAT-SGT-079
    CloseOrderedRun(3); // FEAT-SGT-079: the recorder is idle: the command thread stops waiting for chunks
    if (!NativeBeginAheadAllowed(reuse, intel, parallel, worker, Ctx().stream.list != nullptr, ring_available)) return;
    Begin();
}

CmdBuf NativeRenderer::CmdOf(Native::Rhi::CommandList& list) const {
    if (Ctx().stream.list == &list) return Ctx().stream.cmd;
    if (Ctx().hud_stream.list == &list) return Ctx().hud_stream.cmd; // GT7-UW
    if (Ctx().hud_black_stream.list == &list) return Ctx().hud_black_stream.cmd; // DLSS-GT7-001
    ASSERT_MSG(list.NativeHandleSlot() == nullptr, "Deferred list is not the active stream");
    return CmdBuf{vk::CommandBuffer{Handle<VkCommandBuffer_T>(list.NativeHandle())}};
}

NativeRenderer::Stream& NativeRenderer::Begin() {
    HitReaderCheck(); // FEAT-SGT-079 (HITS): may make and retire mirrors (reads their stamps)
    CtxCheck(1);
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::Begin}; // DIAG-SGT-023
    // DLSS-GT7-001: work other than a HUD draw of the open batch runs after the batch.
    if (temporal.hud_batch_open && !Ctx().display_draw_now) {
        GateNote(GateSite::HudBatch); // FEAT-SGT-079
        Native::LockTime::NoteFreeRead(Native::LockTime::FreeHudClose); // FEAT-SGT-079 (free1)
        CloseHudBatch();
    }
    Stream& s = Ctx().stream;
    if (OrderNumbersOn()) StampJob(s); // FEAT-SGT-079
    if (s.list) {
        return s;
    }
    // FEAT-SGT-079 (free27): a draw without `mutex` begins its list without it, unless something there needs it
    // (each taken by reason, before anything is changed): write-backs queued (the opening barrier flushes them),
    // mirrors pending (made behind it), Intel's direct list, GPU timing, a parallel sidecar or occlusion pending
    // (the barrier's EndRendering), and in AcquireList another slot's context or a ring not this context's own. Otherwise the opening barrier goes into its own list (OpeningBarrierFree), which
    // the sequencer replays at the list's place in job order.
    namespace L = Native::LockTime;
    bool free_begin = L::Free27On() && L::FreeStretchNow();
    if (free_begin) {
        const auto take = [&](u32 reason) {
            FreeBeginTake(reason);
            free_begin = false;
        };
        // The full barrier's EndRendering has work only with a parallel-recording sidecar or occlusion pending.
        if (r.instance.IsIntel() || GpuTimeOn() || FindParallelRuntime(this) ||
            (occlusion && OcclusionSeqLevel() < 2 && occlusion->book.HasPending())) { // free59: =2 reads no book
            take(L::BeginOther);
        } else if (wb_shared_hint || Ctx().wb_own_hint || writebacks_due) {
            take(L::BeginWritebacks);
        } else {
            bool pending = false;
            {
                std::scoped_lock lock{mirror_queue_mutex};
                pending = !pending_mirrors.empty();
            }
            if (pending) take(L::BeginMirrors);
        }
    } else {
        L::NoteFreeRead(L::FreeNewList); // FEAT-SGT-079 (free1)
    }
    // Zero permanently disables receipts after incarnation overflow.
    s.upload_incarnation=s.upload_incarnation && s.upload_incarnation!=UINT64_MAX ? s.upload_incarnation+1 : 0;
    UploadMemoFor(this).Clear(); // new list: old upload-buffer bindings cannot be reused
    if (Ctx().snapshot_upload_memo) Ctx().snapshot_upload_memo->Clear();
    if (r.instance.IsIntel()) {
        // FIX-188: Intel Arc (#65) records into the scheduler's own command buffer.
        r.scheduler.EndRendering();
        const vk::CommandBuffer direct = r.scheduler.DirectCommandBuffer();
        s.cmd = CmdBuf{direct};
        s.wrapped_list = device->WrapCommandBuffer(
            reinterpret_cast<u64>(static_cast<VkCommandBuffer>(direct)));
        s.list = s.wrapped_list.get();
    } else {
        free_begin = AcquireList(s, free_begin); // PERF-GT7-018 (free27: false once it took `mutex`)
    }
    BookListBegun(s); // FEAT-SGT-079 (free17)
    if (!s.lds_readers.empty()) {
        // PERF-GT7-060: a list ends through EndRendering, which records them; none may be left.
        static std::atomic<u32> logged{};
        if (Sample(logged)) {
            LOG_ERROR(Render_Vulkan, "PERF-GT7-060: {} reader passes left from an ended list",
                      s.lds_readers.size());
        }
        s.lds_readers.clear();
        s.lds_bytes = 0;
    }
    s.rendering = false;
    s.dynamic.Invalidate();
    s.pipelines.Invalidate();
    s.vertex_state_known = false; // OPT-005
    s.commands = 0;
    s.run_program = 0; // PERF-GT7-043
    s.run_queue = ~0u; // PERF-SGT-245
    s.run_texels.Clear(); // PERF-GT7-057
    GpuTimeBegin(s); // DIAG-GT7-001: the first segment is the wait for earlier GPU work
    ++s.serial;        // OPT-015
    ForgetBindings(s); // OPT-014
    s.full_barrier_mark = ~u64{0}; // PERF-SGT-447: a list's first full barrier is always recorded
    // What was recorded before this list (earlier lists, the presenter) is finished first.
    if (free_begin && L::FreeStretchNow()) {
        OpeningBarrierFree(s); // FEAT-SGT-079 (free27): no write-backs queued, no mirrors pending (seen above)
        Native::LockTime::Count(L::g_free_phase.begin_free);
        return s;
    }
    if (free_begin) Native::LockTime::Count(L::g_free_phase.begin_lost); // free27: taken in between
    GlobalBarrier();
    MakePendingMirrors(); // NAT-150: behind the barrier the list starts with anyway
    return s;
}

void NativeRenderer::OpeningBarrierFree(Stream& s) {
    // FEAT-SGT-079 (free27): GlobalBarrierWith for a new list begun without `mutex`: nothing is rendering yet and
    // nothing was recorded into the list, so the barrier is always recorded; no write-backs to flush (the hints
    // said none queued) and no GPU timing (that took `mutex`). Its ordered bit needs no `mutex`: the barrier is in
    // this recorder's own list, which the sequencer replays at its place in job order.
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::GlobalBarrier}; // DIAG-SGT-023
    ++s.resource_recording_serial;
    Native::LockTime::OwnRecord own_record;
    Native::LockTime::NoteOrdered(Native::LockTime::OrdGlobalBarrier);
    Native::LockTime::NoteGlobalBarrier(true);
    const vk::MemoryBarrier2 barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
    };
    s.cmd.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
    CommandRing* const ring = s.cmd.Ring();
    s.full_barrier_ring = ring; // PERF-SGT-447
    if (ring) s.full_barrier_mark = ring->Recorded();
    s.written.Clear();
    s.buffers_written = false;
    s.attach_dirty.Clear();
    s.read.Clear();
    s.run_texels.Clear();
}
namespace {
constexpr u64 GridBlockSize = 0xd5c00;
constexpr u64 GridPrograms[] = {0x5ddb85fd, 0x1efca59c, 0x02fd4648, 0x1efe03c4,
                                0x929a4548, 0x580bb020, 0x496e23e1, 0xebdbf166};
} // namespace

std::optional<std::pair<vk::Buffer, u64>> NativeRenderer::GridScratch(const Shader::Info* stage,
                                                                      VAddr base, u64 size) {
    if (GridVramMode() == 0) return std::nullopt;
    auto& places = Grid().places;
    auto& pending = Grid().pending;
    auto* direct = r.buffer_cache.GetDirectMemory();
    const auto guest_view = [&](VAddr at) -> std::optional<std::pair<vk::Buffer, u64>> {
        if (!direct || !direct->EnsureImported(at, GridBlockSize)) return std::nullopt;
        const auto found = direct->FindBuffer(at, GridBlockSize);
        if (!found) return std::nullopt;
        return std::pair{found->first->Handle(), found->second};
    };
    const auto write_back = [&] {
        const auto it = places.find(pending);
        const auto view = it == places.end() ? std::nullopt : guest_view(pending);
        if (!view) {
            static std::atomic<u32> logged{};
            if (Sample(logged)) {
                LOG_ERROR(Render_Vulkan, "PERF-SGT-284: no guest view to write {:#x} back to",
                          pending);
            }
            pending = 0;
            return;
        }
        auto& e = it->second;
        EndRendering();
        Ctx().stream.list->Barrier(Native::Rhi::ScopeAll, Native::Rhi::ScopeTransfer);
        const vk::Buffer src{Handle<VkBuffer_T>(e.buffer->NativeHandle())};
        if (GridVramMode() == 1 && !e.before) {
            e.before = device->CreateBuffer({.size = GridBlockSize,
                                             .usage = Native::Rhi::BufferUsageStorage |
                                                      Native::Rhi::BufferUsageTransferDst,
                                             .memory = Native::Rhi::MemoryKind::DeviceLocal,
                                             .name = "GT7 grid written back"});
            e.before_valid = false;
        }
        const bool diff = e.before && e.before_valid && writeback_pipeline &&
                          view->second % r.instance.StorageMinAlignment() == 0;
        if (diff) {
            // PERF-SGT-288: the changed 16-byte words only.
            auto guest = device->WrapBuffer(reinterpret_cast<u64>(static_cast<VkBuffer>(view->first)),
                                            view->second + GridBlockSize);
            const std::array<Native::Rhi::Binding, 3> inputs{{
                {.slot = 0, .type = Native::Rhi::BindingType::StorageBuffer,
                 .buffer = e.buffer.get(), .offset = 0, .size = GridBlockSize},
                {.slot = 1, .type = Native::Rhi::BindingType::StorageBuffer,
                 .buffer = e.before.get(), .offset = 0, .size = GridBlockSize},
                {.slot = 2, .type = Native::Rhi::BindingType::StorageBuffer,
                 .buffer = guest.get(), .offset = view->second, .size = GridBlockSize}}};
            const u32 count = static_cast<u32>(GridBlockSize / 16);
            Ctx().stream.list->Barrier(Native::Rhi::ScopeAll, Native::Rhi::ScopeAll);
            Ctx().stream.list->BindPipeline(writeback_pipeline.get());
            Ctx().stream.list->PushBindings(inputs);
            Ctx().stream.list->PushConstants(
                0, std::span<const u8>{reinterpret_cast<const u8*>(&count), sizeof(count)});
            Ctx().stream.list->Dispatch((count + 63) / 64, 1, 1);
            Ctx().stream.pipelines.Invalidate();
            Ctx().stream.keep.push_back(std::move(guest));
            Ctx().stream.list->Barrier(Native::Rhi::ScopeAll, Native::Rhi::ScopeTransfer);
        } else {
            Ctx().stream.cmd.copyBuffer(src, view->first,
                                        vk::BufferCopy{.srcOffset = 0,
                                                       .dstOffset = view->second,
                                                       .size = GridBlockSize});
        }
        if (e.before) {
            Ctx().stream.cmd.copyBuffer(src, vk::Buffer{Handle<VkBuffer_T>(e.before->NativeHandle())},
                                        vk::BufferCopy{.srcOffset = 0, .dstOffset = 0,
                                                       .size = GridBlockSize});
            e.before_valid = true;
        }
        Ctx().stream.list->Barrier(Native::Rhi::ScopeAll, Native::Rhi::ScopeAll);
        NoteGpuWrite(frame, pending, GridBlockSize); // PERF-SGT-247
        pending = 0;
    };
    if (!stage) {
        if (pending) write_back();
        return std::nullopt;
    }
    if (size == 0 || stage->hw_stage != Shader::HwStage::Compute ||
        std::ranges::find(GridPrograms, stage->pgm_hash) == std::end(GridPrograms)) {
        return std::nullopt;
    }
    // A binding inside a known place uses the copy at its offset: 0x5ddb85fd clears and
    // 0x02fd4648 reads only the grid (the first 512 KB), the others bind the whole block.
    VAddr place = 0;
    for (const auto& [at, known] : places) {
        if (base >= at && base + size <= at + GridBlockSize) {
            place = at;
            break;
        }
    }
    if (place && (base - place) % r.instance.StorageMinAlignment() != 0) {
        static std::atomic<u32> logged{};
        if (Sample(logged)) {
            LOG_ERROR(Render_Vulkan, "PERF-SGT-284: {:#x} binds {:#x}+{:#x} at an offset the "
                      "copy cannot be bound at; guest memory used",
                      stage->pgm_hash, base, size);
        }
        return std::nullopt;
    }
    if (!place) {
        // A new place starts where the block (or its grid, for the clear that opens the pass)
        // is bound; not in a region, which is video memory already (0x5ddb85fd's second
        // dispatch).
        const bool opens = size == GridBlockSize ||
                           (size == 0x80000 && stage->pgm_hash == GridPrograms[0]);
        if (!opens || (base & 0xff) != 0 || RegionOver(base, GridBlockSize)) {
            return std::nullopt;
        }
        place = base;
        if (pending && pending != place) write_back();
        // A place the block moved off (by a few hundred bytes) is not used again.
        std::erase_if(places, [&](auto& known) {
            if (known.first + GridBlockSize <= place || known.first >= place + GridBlockSize) {
                return false;
            }
            Ctx().stream.keep.push_back(std::move(known.second.buffer));
            if (known.second.before) Ctx().stream.keep.push_back(std::move(known.second.before));
            return true;
        });
    }
    if (pending && pending != place) write_back();
    auto& entry = places[place];
    if (!entry.buffer || frame - entry.used_frame > 4) {
        // New, or not used for a while: guest memory may have moved on without the copy.
        entry.before_valid = false;
        const auto view = guest_view(place);
        if (!entry.buffer) {
            entry.buffer = device->CreateBuffer({.size = GridBlockSize,
                                                 .usage = Native::Rhi::BufferUsageStorage |
                                                          Native::Rhi::BufferUsageTransferSrc |
                                                          Native::Rhi::BufferUsageTransferDst,
                                                 .memory = Native::Rhi::MemoryKind::DeviceLocal,
                                                 .name = "GT7 occlusion block"});
        }
        if (!view || !entry.buffer) {
            if (entry.buffer) Ctx().stream.keep.push_back(std::move(entry.buffer));
            if (entry.before) Ctx().stream.keep.push_back(std::move(entry.before));
            places.erase(place);
            return std::nullopt;
        }
        EndRendering();
        Ctx().stream.list->Barrier(Native::Rhi::ScopeAll, Native::Rhi::ScopeTransfer);
        Ctx().stream.cmd.copyBuffer(
            view->first, vk::Buffer{Handle<VkBuffer_T>(entry.buffer->NativeHandle())},
            vk::BufferCopy{.srcOffset = view->second, .dstOffset = 0, .size = GridBlockSize});
        if (entry.before) {
            // Guest memory now equals the copy, so the next write-back can be by changed words.
            Ctx().stream.list->Barrier(Native::Rhi::ScopeTransfer, Native::Rhi::ScopeTransfer);
            Ctx().stream.cmd.copyBuffer(
                vk::Buffer{Handle<VkBuffer_T>(entry.buffer->NativeHandle())},
                vk::Buffer{Handle<VkBuffer_T>(entry.before->NativeHandle())},
                vk::BufferCopy{.srcOffset = 0, .dstOffset = 0, .size = GridBlockSize});
            entry.before_valid = true;
        }
        Ctx().stream.list->Barrier(Native::Rhi::ScopeTransfer, Native::Rhi::ScopeAll);
        if (places.size() > 4) { // GT7 moved its frame memory on: drop the oldest
            auto oldest = places.end();
            for (auto it = places.begin(); it != places.end(); ++it) {
                if (it->first != place &&
                    (oldest == places.end() || it->second.used_frame < oldest->second.used_frame)) {
                    oldest = it;
                }
            }
            if (oldest != places.end()) {
                if (oldest->second.before) Ctx().stream.keep.push_back(std::move(oldest->second.before));
                Ctx().stream.keep.push_back(std::move(oldest->second.buffer));
                places.erase(oldest);
            }
        }
    }
    entry.used_frame = frame;
    pending = place;
    return std::pair{vk::Buffer{Handle<VkBuffer_T>(entry.buffer->NativeHandle())}, base - place};
}

bool NativeRenderer::GpuTimeOn() {
    static const bool on = [] {
        const char* env = Common::DiagEnv("SHADGT_DIAG_GPU_TIME");
        return env && env[0] == '1';
    }();
    return on;
}

void NativeRenderer::GpuTimeBegin(Stream& s) {
    if (!GpuTimeOn() || s.wrapped_list) {
        return;
    }
    vk::QueryPool pool{};
    if (!gpu_timing_pools.empty()) {
        pool = gpu_timing_pools.back();
        gpu_timing_pools.pop_back();
    } else {
        const auto [result, made] = r.instance.GetDevice().createQueryPool(vk::QueryPoolCreateInfo{
            .queryType = vk::QueryType::eTimestamp,
            .queryCount = GpuTimeQueries,
        });
        if (result != vk::Result::eSuccess) {
            return;
        }
        pool = made;
    }
    auto timing = std::make_unique<GpuTiming>();
    timing->pool = pool;
    timing->frame = frame;
    timing->cpu_s =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - gpu_timing_start).count();
    timing->segments.emplace_back();
    const auto& registry_stats = registry->GetStats();
    timing->uploads_at = registry_stats.uploads.load(std::memory_order_relaxed);
    timing->upload_bytes_at = registry_stats.upload_bytes.load(std::memory_order_relaxed);
    s.cmd.resetQueryPool(pool, 0, GpuTimeQueries);
    s.cmd.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, pool, timing->used++);
    s.gpu_timing = std::move(timing);
}

void NativeRenderer::GpuTimeMark(Stream& s) {
    GpuTiming* t = s.gpu_timing.get();
    if (!t || t->used + 1 >= GpuTimeQueries) {
        return; // (past the pool's size the rest of the list goes in its last segment)
    }
    const auto& registry_stats = registry->GetStats();
    const u64 uploads = registry_stats.uploads.load(std::memory_order_relaxed);
    const u64 upload_bytes = registry_stats.upload_bytes.load(std::memory_order_relaxed);
    GpuSegment& seg = t->segments.back();
    seg.uploads += u32(uploads - t->uploads_at);
    seg.upload_bytes += upload_bytes - t->upload_bytes_at;
    t->uploads_at = uploads;
    t->upload_bytes_at = upload_bytes;
    s.cmd.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, t->pool, t->used++);
    t->segments.emplace_back();
}

void NativeRenderer::GpuTimeEnd(Stream& s, u64 tick) {
    GpuTiming* t = s.gpu_timing.get();
    if (!t) {
        return;
    }
    if (t->used + 1 < GpuTimeQueries) {
        GpuTimeMark(s); // the end, with an empty segment after it
        t->segments.pop_back();
    }
    t->tick = tick;
    t->cpu_end_s =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - gpu_timing_start).count();
    gpu_timing_pending.push_back(std::move(s.gpu_timing));
}

void NativeRenderer::GpuTimeCollect() {
    if (gpu_timing_pending.empty()) {
        return;
    }
    const double period_ms = double(r.instance.GetImageLimits().timestampPeriod) / 1e6;
    const vk::Device vk_device = r.instance.GetDevice();
    static thread_local std::vector<u64> stamps;
    while (!gpu_timing_pending.empty()) {
        GpuTiming& t = *gpu_timing_pending.front();
        // FIX-GT7-014: only once the list's submission is done. A pool used before can still
        // report that use's results until the GPU runs this list's reset: eSuccess alone took
        // them for this list's, and the pool went back to the free ones while the GPU had it.
        if (!r.scheduler.IsFree(t.tick)) {
            break; // later lists come after it
        }
        stamps.assign(t.used, 0);
        const vk::Result result = vk_device.getQueryPoolResults(
            t.pool, 0, t.used, stamps.size() * sizeof(u64), stamps.data(), sizeof(u64),
            vk::QueryResultFlagBits::e64);
        if (result == vk::Result::eNotReady) {
            break; // the GPU has not run it yet (later lists come after it)
        }
        if (result == vk::Result::eSuccess && t.used >= 2) {
            const double list_ms = double(stamps[t.used - 1] - stamps[0]) * period_ms;
            const double gap_ms = gpu_timing_prev_end != 0 && stamps[0] > gpu_timing_prev_end
                                      ? double(stamps[0] - gpu_timing_prev_end) * period_ms
                                      : 0.0;
            gpu_timing_prev_end = stamps[t.used - 1];
            // On the CPU: from the previous list's end to this one's start (a GPU gap about as
            // long means the GPU waited for the recorder; much longer, it ran other work).
            const double cpu_gap_ms =
                gpu_timing_prev_cpu_end != 0.0 ? (t.cpu_s - gpu_timing_prev_cpu_end) * 1000.0 : 0.0;
            gpu_timing_prev_cpu_end = t.cpu_end_s;
            auto& st = gpu_time_stats;
            ++st.lists;
            st.busy_ms += list_ms;
            st.max_list_ms = std::max(st.max_list_ms, list_ms);
            st.max_gap_ms = std::max(st.max_gap_ms, gap_ms);
            // The slowest segments of a slow list (or after a long gap), with what they held.
            std::vector<std::pair<double, u32>> segs;
            for (u32 i = 0; i + 1 < t.used && i < t.segments.size(); ++i) {
                segs.emplace_back(double(stamps[i + 1] - stamps[i]) * period_ms, i);
            }
            std::ranges::sort(segs, std::greater{});
            const bool slow = list_ms >= 20.0 || gap_ms >= 20.0 ||
                              (!segs.empty() && segs.front().first >= 10.0);
            if (slow) {
                ++st.slow;
                std::string text;
                for (size_t k = 0; k < std::min<size_t>(segs.size(), 4); ++k) {
                    const auto [ms, i] = segs[k];
                    const GpuSegment& g = t.segments[i];
                    text += fmt::format(
                        "; seg {}/{} {:.2f} ms: {} draws (max {} prims, ps {:#x}), {} dispatches "
                        "(max {} groups, cs {:#x}), {} uploads ({} KB)",
                        i, t.segments.size(), ms, g.draws, g.max_prims, g.max_prims_ps,
                        g.dispatches, g.max_groups, g.max_groups_cs, g.uploads,
                        g.upload_bytes / 1024);
                }
                u32 draws = 0, dispatches = 0;
                for (const GpuSegment& g : t.segments) {
                    draws += g.draws;
                    dispatches += g.dispatches;
                }
                LOG_WARNING(Render_Vulkan,
                            "DIAG-GT7-001: frame {} at {:.2f} s: list {:.2f} ms on the GPU "
                            "({} draws, {} dispatches, {} segments, recorded in {:.2f} ms), "
                            "started {:.2f} ms after the previous list ended on the GPU ({:.2f} "
                            "ms on the CPU){}",
                            t.frame, t.cpu_s, list_ms, draws, dispatches, t.segments.size(),
                            (t.cpu_end_s - t.cpu_s) * 1000.0, gap_ms, cpu_gap_ms, text);
            }
        }
        gpu_timing_pools.push_back(t.pool);
        gpu_timing_pending.pop_front();
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - gpu_timing_report >= std::chrono::seconds{10}) {
        auto& st = gpu_time_stats;
        LOG_WARNING(Render_Vulkan,
                    "DIAG-GT7-001 (10 s): {} lists, {:.0f} ms on the GPU in them, longest list "
                    "{:.2f} ms, longest gap between lists {:.2f} ms, {} slow lists logged",
                    st.lists, st.busy_ms, st.max_list_ms, st.max_gap_ms, st.slow);
        st = {};
        gpu_timing_report = now;
    }
}

bool NativeRenderer::LdsBatchOn() {
    static const bool on = [] { const char* p = std::getenv("SHADGT_NATIVE_LDS_BATCH");
                                return !(p && p[0] == '0'); }();
    return on;
}

bool NativeRenderer::CaptureLdsReader(LdsReader& reader, const DrawBindings& b) {
    auto& out = reader.bindings;
    out.buffers.assign(b.buffers.begin(), b.buffers.end());
    out.images.assign(b.images.begin(), b.images.end());
    out.writes = b.writes;
    out.write_sets = b.write_sets;
    out.push = b.push;
    // FEAT-SGT-085: its tables, or (made from the writes) the rows they need: without them
    // PushBindless turned such a reader down.
    out.bindless_rows.assign(b.bindless_rows.begin(), b.bindless_rows.end());
    out.direct_tables = b.direct_tables;
    out.verify_tables = b.verify_tables;
    out.table_sets = b.table_sets;
    out.tables = b.tables;
    out.buffer_places.assign(b.buffer_places.begin(), b.buffer_places.end());
    out.image_places.assign(b.image_places.begin(), b.image_places.end());
    out.heap = b.heap;
    out.slot_sequence = b.slot_sequence;
    const auto index_of = [](const auto* info, u32 count, const auto& from) {
        if (!info) return u32{~0u};
        const auto at = reinterpret_cast<uintptr_t>(info);
        const auto begin = reinterpret_cast<uintptr_t>(from.data());
        using Info = std::remove_cvref_t<decltype(*info)>;
        if (at < begin || (at - begin) % sizeof(Info) != 0 ||
            (at - begin) / sizeof(Info) > from.size() ||
            count > from.size() - (at - begin) / sizeof(Info)) return u32{~0u - 1};
        return u32((at - begin) / sizeof(Info));
    };
    for (auto& write : out.writes) {
        if (write.pNext || write.pTexelBufferView) return false;
        const u32 buffer = index_of(write.pBufferInfo, write.descriptorCount, b.buffers);
        const u32 image = index_of(write.pImageInfo, write.descriptorCount, b.images);
        if (buffer == ~0u - 1 || image == ~0u - 1) return false;
        reader.infos.emplace_back(buffer, image);
        write.pBufferInfo = nullptr;
        write.pImageInfo = nullptr;
    }
    return true;
}

void NativeRenderer::BindGraphics(Stream& s, const GraphicsPipeline& pipeline,
                                  const std::shared_ptr<const void>& owner) {
    const CmdBuf cmdbuf{s.cmd};
    if (pipeline.UsesShaderObjects()) {
        ASSERT_MSG(owner && owner.get() == &pipeline, "Shader object pipeline must outlive deferred recording");
        static const bool delta = [] {
            const char* env = std::getenv("SHADGT_SO_DELTA");
            std::error_code ec;
            return !(env && env[0] == '0') && !std::filesystem::exists("so_delta.off", ec) && !ec;
        }();
        const bool known = delta && s.so_known && s.so_epoch == s.pipelines.InvalidationEpoch();
        const auto previous = s.so_state;
        const auto shaders = s.so_shaders;
        const auto* bound = &pipeline;
        cmdbuf.Run([bound, owner, known, previous, shaders](vk::CommandBuffer cmd) {
            bound->BindShaderObjects(cmd, known ? &previous : nullptr, known ? &shaders : nullptr);
        });
        // DIAG-GTS-446 (diagnosis, SHADGT_SO_RESEND_STATE=1): after a pipeline, a shader-object bind
        // records all the dynamic state and the vertex input again, after the bind. On NVIDIA a
        // shader-object draw right after a pipeline draw drew black (GT Sport's garage floor, after
        // a depth-only pre-pass pipeline) though its state was valid; this did not change it.
        static const bool resend_state = [] {
            const char* env = std::getenv("SHADGT_SO_RESEND_STATE");
            return env && env[0] == '1';
        }();
        // DIAG-GTS-448: SHADGT_SO_TOGGLE_STATE=1 first sets every colour target's write mask to
        // nothing and back, in case the driver skips a write-mask call with the value it thinks
        // it has (the floor drew depth but no colour after a depth-only pipeline pass).
        static const bool toggle_state = [] {
            const char* env = std::getenv("SHADGT_SO_TOGGLE_STATE");
            return env && env[0] == '1';
        }();
        if (!known && toggle_state && r.instance.IsDynamicColorWriteMaskSupported()) {
            const ColorWriteMasks none{};
            cmdbuf.setColorWriteMaskEXT(0, none);
            s.dynamic.Invalidate();
            s.dynamic.Commit(r.instance, cmdbuf);
        }
        if (!known && resend_state) {
            s.dynamic.Invalidate();
            s.dynamic.Commit(r.instance, cmdbuf);
            if (r.instance.IsVertexInputDynamicState() && s.vertex_state_known) {
                cmdbuf.setVertexInputEXT(s.input_bindings, s.attributes);
            }
        }
        if (!known) s.pipelines.Invalidate();
        // FIX-GTS-420/421: a shader-object bind forgets the push constants and descriptor sets
        // OPT-014 remembers (binding_commands), so the next PushBindings issues them again.
        // With shader objects and the memo on, GT Sport's grass tufts drew over the road a while
        // into a race; every run with the memo off for shader-object draws was correct.
        // SHADGT_SO_BINDINGS: always (default) at every shader-object bind; change only when the
        // bind changes the shaders (FIX-GTS-420); keep as before.
        static const int so_bindings = [] {
            const char* env = std::getenv("SHADGT_SO_BINDINGS");
            const std::string_view value = env ? env : "";
            return value == "keep" ? 0 : value == "change" ? 1 : 2;
        }();
        if (so_bindings == 2 || (so_bindings == 1 && !(known && shaders == pipeline.ShaderObjects()))) {
            if (AnyBinder()) {
                s.binding_commands_stale = true; // FEAT-SGT-022: the binder may be using them
            } else {
                s.binding_commands.Invalidate();
            }
        }
        s.so_epoch = s.pipelines.InvalidationEpoch();
        s.so_known = true;
        s.so_state = pipeline.GetShaderObjectState();
        s.so_shaders = pipeline.ShaderObjects();
    } else {
        s.so_known = false;
        s.pipelines.Graphics(pipeline.Handle(), [&] {
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline.Handle());
            if (pipeline.SampleLocationSamples() != 0) {
                s.dynamic.ResendSampleLocations(cmdbuf); // NEO-GTS-508
            }
        });
    }
}

void NativeRenderer::FlushLdsReaders(u32) {
    Stream& s = Ctx().stream;
    if (s.lds_readers.empty()) return;
    auto readers = std::move(s.lds_readers);
    s.lds_readers.clear();
    s.lds_bytes = 0;
    const RenderState current = s.render;
    RenderState resumed = current;
    for (u32 i = 0; i < resumed.num_color_attachments; ++i)
        resumed.color_attachments[i].is_clear = false, resumed.color_attachments[i].clear_meta = 0; // free13
    resumed.depth_stencil_attachment.depth_clear = false;
    resumed.depth_stencil_attachment.stencil_clear = false;
    resumed.depth_stencil_attachment.clear_meta = 0; // FEAT-SGT-079 (free13): a resumed pass loads
    if (s.rendering) { s.cmd.endRendering(); s.rendering = false; }
    for (const auto& reader : readers) {
        if (reader.tail_size) s.list->FillBuffer(reader.scratch, reader.tail_offset, reader.tail_size, 0);
    }
    const vk::MemoryBarrier2 barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
    };
    s.cmd.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount=1,.pMemoryBarriers=&barrier});
    BeginRendering(resumed);
    s.render = current;
#ifndef NDEBUG
    int so018_kind = s.so_known ? 0 : 1;
    const auto so018_writer_shaders = s.so_shaders;
    vk::Pipeline so018_pipeline{};
    u32 so018_readers = 0, so018_other = 0, so018_null = 0;
#endif
    s.pipelines.Invalidate();
    s.so_known = false;
    s.vertex_state_known = false;
    for (auto& reader : readers) {
        const auto& pipeline = *reader.pipeline;
#ifndef NDEBUG
        if (pipeline.UsesShaderObjects()) {
            ++so018_readers;
            if (so018_pipeline) { so018_pipeline = vk::Pipeline{}; so018_kind = 2; ++so018_null; }
            if (so018_kind != 0 || so018_writer_shaders != pipeline.ShaderObjects()) ++so018_other;
        } else if (so018_pipeline != pipeline.Handle()) {
            so018_pipeline = pipeline.Handle(); so018_kind = 1;
        }
#endif
        // NEO-GTS-508: the reader's state first, so the bind resends its sample positions.
        s.dynamic = reader.dynamic;
        BindGraphics(s, pipeline, reader.pipeline_owner);
        s.dynamic.Invalidate();
        s.dynamic.Commit(r.instance, CmdBuf{s.cmd});
        RecordVertexIndex(reader.vertices);
        auto& bound = reader.bindings;
        for (size_t i = 0; i < bound.writes.size(); ++i) {
            const auto [buffer, image] = reader.infos[i];
            bound.writes[i].pBufferInfo = buffer != ~0u ? bound.buffers.data() + buffer : nullptr;
            bound.writes[i].pImageInfo = image != ~0u ? bound.images.data() + image : nullptr;
        }
        PushBindings(pipeline, vk::PipelineBindPoint::eGraphics, bound);
        const std::array<u32, 2> words{u32(reader.address), u32(reader.address >> 32)};
        s.cmd.pushConstants(pipeline.GetLayout(), AllGraphicsStageBits,
                           u32(offsetof(Shader::PushData, quad_sample_mask)), 8u, words.data());
        if (bound.failed) {
            // PERF-SGT-478: no tables, so no draw (it would read the last draw's).
        } else if (reader.indexed) {
            if (reader.count) s.cmd.drawIndexed(reader.count, reader.instances, 0,
                                                s32(reader.vertex_offset), reader.first_instance);
        } else s.cmd.draw(reader.count, reader.instances, reader.vertex_offset, reader.first_instance);
        r.scheduler.DeferOperation([owner=std::move(reader.pipeline_owner)] {});
    }
#ifndef NDEBUG
    if (so018_readers) {
        static std::atomic<u64> total_readers{}, total_other{}, total_null{};
        static std::atomic<u32> logged{};
        const u64 readers_so_far = total_readers += so018_readers;
        const u64 other_so_far = total_other += so018_other;
        const u64 null_so_far = total_null += so018_null;
        if (so018_other) {
            if (const u32 n = ++logged; n <= 5 || n % 500 == 0)
                LOG_WARNING(Render_Vulkan, "SO-018: {} readers, {} shader object readers, {} previously wrong ({} after null); totals {}/{}/{} ({} runs)",
                            readers.size(), so018_readers, so018_other, so018_null,
                            readers_so_far, other_so_far, null_so_far, n);
        }
    }
#endif
    s.pipelines.Invalidate();
    s.so_known = false;
    s.dynamic.Invalidate();
    s.vertex_state_known = false;
}

void NativeRenderer::EndRendering(u32 reason, [[maybe_unused]] std::source_location where) {
    if (!Ctx().stream.lds_readers.empty()) FlushLdsReaders(reason);
    RecordPartitionClock end_partition{t_record_partition_end};
    auto* sidecar=FindParallelRuntime(this);
#if !defined(NDEBUG)
    if (Ctx().stream.rendering || (sidecar && sidecar->active)) DiagNotePassEnd(where);
#endif
    if(sidecar)sidecar->descriptor_updates.Flush(r.instance.GetDevice(),PendingDescriptorUpdates::EndPass);
    if(sidecar)sidecar->FinishSerialEligibleRun();
    if (sidecar && sidecar->active) {
        auto& pass=*sidecar->active;
        const auto captured_draws=pass.draws.size(); // transfer can swap the vector
        NATIVE_DIAGNOSTIC(++sidecar->pass_size_hist[std::min<std::size_t>(8,pass.draws.size())]);
        u64 coordinator_start=0,coordinator_end=0;const bool cpu_started=ParallelGateDiagEnabled() && DescriptorThreadCpu100ns(coordinator_start);
        Ctx().stream.rendering=false; // the captured pass has not begun on stream.cmd
        if(sidecar->draw_stream) {
            // CPU recording may already be underway, but all draw preparation
            // stays in this prefix until the complete rendering scope is sealed.
            auto ticket=std::move(sidecar->draw_stream);
            sidecar->coordinator->FinishStream(ticket);
            Ctx().stream.list=sidecar->coordinator->StreamReplacement(ticket);
            ASSERT_MSG(Ctx().stream.list,"stream replacement command list missing");
            Ctx().stream.cmd=StreamCmdOf(*Ctx().stream.list); // PERF-GTS-399
            Ctx().stream.dynamic.Invalidate();Ctx().stream.pipelines.Invalidate();Ctx().stream.vertex_state_known=false;
            sidecar->sync_pins.Queued(sidecar->pin_slot);
            NATIVE_DIAGNOSTIC(++sidecar->queued);
            sidecar->pass_closure.Close(captured_draws,true,reason);
            sidecar->pin_slot=Native::Parallel::SyncOwnerPins<>::Invalid;
            // FinishStream transferred the stable Draw backing to its Job.
            // It must remain untouched until the corresponding GPU fence.
            sidecar->active.reset();sidecar->lease.reset();sidecar->stream_attempted=false;
            if(cpu_started && DescriptorThreadCpu100ns(coordinator_end) && coordinator_end>=coordinator_start) {
                NATIVE_DIAGNOSTIC(sidecar->coordinator_cpu_100ns+=coordinator_end-coordinator_start);NATIVE_DIAGNOSTIC(++sidecar->coordinator_cpu_samples);
            }
            return;
        }
        bool queued=false;
        if((pass.draws.size()>=8 || ParallelSmallPassBatchEnabled()) && !sidecar->closing) {
            const auto reset=[&]() noexcept {Ctx().stream.dynamic.Invalidate();Ctx().stream.pipelines.Invalidate();Ctx().stream.vertex_state_known=false;};
            if(Native::Parallel::RotateSegment(*sidecar->coordinator,*device,sidecar->epoch,
                    Ctx().stream.list,[this]{return AcquireReplacementList();},sidecar->lease,64*1024,reset,
#if !defined(NDEBUG)
                    &sidecar->rotation_diag
#else
                    nullptr
#endif
                    )) {
                Ctx().stream.cmd = StreamCmdOf(*Ctx().stream.list); // PERF-GTS-399
                std::size_t bytes=sizeof(pass)+pass.draws.capacity()*sizeof(Native::Parallel::Draw);
                for(const auto& draw:pass.draws) bytes+=draw.descriptor_bytes;
                try {queued=pass.draws.size()>=8 ? (sidecar->transfer_applied_mode.Enabled() ? sidecar->coordinator->TryPassTransfer(sidecar->epoch,pass,bytes) : sidecar->coordinator->TryPass(sidecar->epoch,pass,bytes)) : sidecar->coordinator->TrySmallPass(sidecar->epoch,pass,bytes);}
                catch(const std::bad_alloc&) {if(pass.draws.size()<8)NATIVE_DIAGNOSTIC(++sidecar->small_admission_exceptions);else NATIVE_DIAGNOSTIC(++sidecar->large_admission_exceptions);queued=false;}
            }
        }
        if(queued) {NATIVE_DIAGNOSTIC(++sidecar->queued);sidecar->sync_pins.Queued(sidecar->pin_slot);} else {
            NATIVE_DIAGNOSTIC(++sidecar->synchronous);
            ASSERT_MSG(Native::Parallel::RecordPass(Ctx().stream.cmd,r.instance,pass),"parallel pass synchronous fallback failed");
            ASSERT_MSG(sidecar->sync_pins.Tag(sidecar->pin_slot,sidecar->epoch),"parallel synchronous owner pin failed");
            Ctx().stream.dynamic.Invalidate();Ctx().stream.pipelines.Invalidate();Ctx().stream.vertex_state_known=false;
        }
        sidecar->pass_closure.Close(captured_draws,queued,reason);
        pass.draws.clear();sidecar->scratch_draws.swap(pass.draws);
        sidecar->pin_slot=Native::Parallel::SyncOwnerPins<>::Invalid;
        sidecar->active.reset();sidecar->lease.reset();
        if(cpu_started && DescriptorThreadCpu100ns(coordinator_end) && coordinator_end>=coordinator_start) {
            NATIVE_DIAGNOSTIC(sidecar->coordinator_cpu_100ns+=coordinator_end-coordinator_start);NATIVE_DIAGNOSTIC(++sidecar->coordinator_cpu_samples);
        }
        return;
    }
    if (Ctx().stream.rendering) {
        Ctx().stream.cmd.endRendering();
        Ctx().stream.rendering = false;
    }
    if (occlusion && OcclusionSeqLevel() >= 2) {
        // FEAT-SGT-079 (free59): the book is the replay side's; a take entry when a ZPASS event was recorded since
        // this thread's last one (a hint only: SetPredication takes too).
        static thread_local u64 seen = 0;
        const u64 now = occlusion->events_recorded.load(std::memory_order_relaxed);
        if (now != seen && Ctx().stream.list && !Ctx().stream.hud) {
            seen = now;
            RecordOcclusionTake();
        }
    } else if (occlusion && occlusion->book.HasPending()) {
        Native::LockTime::FreeTakeAt(Native::LockTime::PointOcclusion); // FEAT-SGT-079 (free21): `mutex`'s
        FlushOcclusion(); // FIX-SGT-314
    }
}

namespace {
/// FIX-SGT-357: set by the renderer before its first OcclusionPredicationOn: false on AMD GPUs.
std::atomic<bool> occlusion_predication_default{true};
} // namespace

void NativeRenderer::SetOcclusionPredicationDefault(bool on) {
    occlusion_predication_default.store(on, std::memory_order_relaxed);
}

bool NativeRenderer::OcclusionPredicationOn() {
    // FIX-SGT-314: SHADGT_OCCLUSION_PREDICATION=0 draws every predicated draw, as before.
    // FIX-SGT-357: off by default on AMD GPUs, where it lost the GPU in GT7 races (RyGT #273,
    // RX 9060 XT); =1 turns it on there.
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_OCCLUSION_PREDICATION");
        if (env && *env) {
            return env[0] != '0';
        }
        return occlusion_predication_default.load(std::memory_order_relaxed);
    }();
    return on;
}

void NativeRenderer::OnZpassDone(VAddr address) {
    if (occlusion && OcclusionSeqLevel() >= 2) {
        // FEAT-SGT-079 (free59): an entry the replay side runs in GPU order, in a list (Begin opens one).
        Begin();
        occlusion->events_recorded.fetch_add(1, std::memory_order_relaxed);
        Ctx().stream.cmd.Invoke([o = occlusion.get(), address](vk::CommandBuffer) {
            std::scoped_lock lock{o->seq_mutex};
            Native::LockTime::SkipCount(Native::LockTime::OccEvents);
            o->book.Event(address);
        });
        return;
    }
    if (occlusion) {
        occlusion->book.Event(address);
    }
}

void NativeRenderer::SetPredication(const GuestPredication& predication) {
    if (!occlusion) {
        return;
    }
    if (OcclusionSeqLevel() >= 2) {
        // FEAT-SGT-079 (free59): predicate and inverted are the replay side's. A ZPASS predication ends the pass
        // whatever the book holds (the record side does not read it), so the replay side can flush the query's
        // count outside a pass before the draws that read it.
        const bool zpass = predication.op == 1 && !predication.continued;
        if (zpass) {
            Begin();
            EndRendering();
        } else {
            Begin();
        }
        const Stream& s = Ctx().stream;
        namespace L = Native::LockTime;
        // A HUD list still current (its batch kept open for a display draw): the entry goes into it, replayed where
        // that list is; counted (the risk: a clear or set late for the scene's draws between).
        if (s.hud) L::SkipCount(L::OccPredHud);
        const bool can_flush = zpass && s.list && !s.rendering && !s.hud;
        s.cmd.Invoke([o = occlusion.get(), zpass, can_flush, into_list = s.cmd.IntoList(),
                      address = predication.address,
                      inverted = !predication.draw_if_visible](vk::CommandBuffer c) {
            std::scoped_lock lock{o->seq_mutex};
            o->predicate = OcclusionQueryBook::NoSlot;
            if (!zpass) return;
            const auto found = o->book.Find(address);
            if (found.slot == OcclusionQueryBook::NoSlot) {
                L::SkipCount(L::OccPredNoSlot);
                return;
            }
            if (found.pending) {
                if (!can_flush) { // drawn as before
                    L::SkipCount(L::OccPredNotFlushed);
                    return;
                }
                OcclusionReplayTake(*o, c, into_list);
                if (o->book.Find(address).pending) {
                    L::SkipCount(L::OccPredNotFlushed);
                    return;
                }
            }
            L::SkipCount(L::OccPredSet);
            o->predicate = found.slot;
            o->inverted = inverted;
        });
        return;
    }
    auto& o = *occlusion;
    o.predicate = OcclusionQueryBook::NoSlot;
    // Only a ZPASS count is followed; a continued predication (several queries combined) or
    // another operation draws as before.
    if (predication.op != 1 || predication.continued) {
        return;
    }
    const auto found = o.book.Find(predication.address);
    if (found.slot == OcclusionQueryBook::NoSlot) {
        return;
    }
    if (found.pending) {
        // Its count is copied outside a pass, before the draws read it.
        Begin();
        EndRendering();
        if (o.book.Find(predication.address).pending) {
            return; // not flushed (a HUD list is current): drawn as before
        }
    }
    o.predicate = found.slot;
    o.inverted = !predication.draw_if_visible;
}

void NativeRenderer::FlushOcclusion() {
    auto& o = *occlusion;
    const Stream& s = Ctx().stream;
    if (!s.list || s.rendering || s.hud) {
        return;
    }
    o.book.TakePending(o.flushes);
    const CmdBuf cmd{s.cmd};
    const vk::Buffer words{Handle<VkBuffer_T>(o.words->NativeHandle())};
    if (OcclusionSeqOn() && !o.flushes.empty()) {
        FlushOcclusionSeq(cmd, words);
        return;
    }
    const auto barrier = [&](vk::PipelineStageFlags2 src_stage, vk::AccessFlags2 src_access,
                             vk::PipelineStageFlags2 dst_stage, vk::AccessFlags2 dst_access) {
        const vk::MemoryBarrier2 memory{.srcStageMask = src_stage,
                                        .srcAccessMask = src_access,
                                        .dstStageMask = dst_stage,
                                        .dstAccessMask = dst_access};
        cmd.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &memory});
    };
    // The draws predicated on the words before read them before they change.
    barrier(vk::PipelineStageFlagBits2::eConditionalRenderingEXT,
            vk::AccessFlagBits2::eConditionalRenderingReadEXT,
            vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite);
    // Runs of consecutive slots are copied (and reset) by one command each.
    const auto runs = [&](auto wanted, auto&& record) {
        for (size_t i = 0; i < o.flushes.size();) {
            if (!wanted(o.flushes[i])) {
                ++i;
                continue;
            }
            size_t end = i + 1;
            while (end < o.flushes.size() && wanted(o.flushes[end]) &&
                   o.flushes[end].slot == o.flushes[end - 1].slot + 1) {
                ++end;
            }
            record(o.flushes[i].slot, u32(end - i));
            i = end;
        }
    };
    using Fill = OcclusionQueryBook::Fill;
    runs([](const auto& f) { return f.fill == Fill::Query; },
         [&](u32 first, u32 count) {
             cmd.copyQueryPoolResults(o.pool, first, count, words, u64(first) * sizeof(u32),
                                      sizeof(u32), vk::QueryResultFlagBits::eWait);
         });
    runs([](const auto& f) { return f.fill == Fill::Visible; }, [&](u32 first, u32 count) {
        cmd.fillBuffer(words, u64(first) * sizeof(u32), u64(count) * sizeof(u32), 1);
    });
    runs([](const auto& f) { return f.reset; },
         [&](u32 first, u32 count) { cmd.resetQueryPool(o.pool, first, count); });
    barrier(vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite,
            vk::PipelineStageFlagBits2::eConditionalRenderingEXT,
            vk::AccessFlagBits2::eConditionalRenderingReadEXT);
}

// FEAT-SGT-079 (free58, SHADGT_OCCLUSION_SEQ=1): the flush is one entry the sequencer runs where the list is
// replayed, in the order the GPU runs the lists. The book (record side) still says which slots are flushed and
// whether a slot's fill is its query; the replay side copies a query (with WAIT) only if the use the book flushes
// was begun and ended there, in this command buffer or (for a flush into a recorder's list) in one replayed
// before it, which the GPU runs first: never a wait on a query whose end is in a list not run yet. Any other
// slot's word is filled with 1 (visible: drawn, as before FIX-SGT-314). A slot ended there, by whichever use, is
// reset after the copies, so its next begin finds it reset.
void NativeRenderer::FlushOcclusionSeq(const CmdBuf& cmd, vk::Buffer words) {
    auto& o = *occlusion;
    using Flush = OcclusionPredication::SeqFlush;
    o.seq_flushes.clear();
    for (const auto& f : o.flushes) {
        o.seq_flushes.push_back(Flush{f.slot, o.uses[f.slot], f.fill == OcclusionQueryBook::Fill::Query ? 1u : 0u});
    }
    const u32 first = o.seq_flushes.front().slot, last = o.seq_flushes.back().slot; // TakePending sorts them
    const vk::QueryPool pool = o.pool;
    const bool into_list = cmd.IntoList();
    const std::array<u64, 6> note{reinterpret_cast<u64>(static_cast<VkQueryPool>(pool)), first, last - first + 1,
                                  reinterpret_cast<u64>(static_cast<VkBuffer>(words)), u64(first) * sizeof(u32), 0};
    cmd.InvokeQueryItems<Flush>(note, o.seq_flushes.data(), u32(o.seq_flushes.size()),
                                [op = &o, into_list](vk::CommandBuffer c, u32 n, const Flush* items) {
        std::scoped_lock lock{op->seq_mutex};
        OcclusionReplayFlush(*op, c, into_list, n, items);
    });
}

void NativeRenderer::OcclusionReplayFlush(OcclusionPredication& o, vk::CommandBuffer c, bool into_list, u32 n,
                                          const OcclusionPredication::SeqFlush* items) {
    namespace L = Native::LockTime;
    using Flush = OcclusionPredication::SeqFlush;
    const vk::QueryPool pool = o.pool;
    const vk::Buffer words{Handle<VkBuffer_T>(o.words->NativeHandle())};
    L::SkipCount(L::OccFlushes);
    const auto barrier = [&](vk::PipelineStageFlags2 src_stage, vk::AccessFlags2 src_access,
                             vk::PipelineStageFlags2 dst_stage, vk::AccessFlags2 dst_access) {
        const vk::MemoryBarrier2 memory{.srcStageMask = src_stage,
                                        .srcAccessMask = src_access,
                                        .dstStageMask = dst_stage,
                                        .dstAccessMask = dst_access};
        c.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &memory});
    };
    // free59: a slot ended in another command buffer than a flush outside a recorder's list is neither copied nor
    // reset there; the slot's next flush into a list resets it (until then its begins are left out: visible).
    const auto trusted = [&](const OcclusionPredication::SeqSlot& slot) {
        return into_list || slot.ended_in == static_cast<VkCommandBuffer>(c);
    };
    const auto copied = [&](const Flush& f) {
        const auto& slot = o.seq[f.slot];
        return f.query != 0 && slot.begun == f.use && slot.ended == f.use && trusted(slot);
    };
    const auto ended_here = [&](const Flush& f) {
        const auto& slot = o.seq[f.slot];
        return slot.begun != 0 && slot.ended == slot.begun && trusted(slot);
    };
    const auto runs = [&](auto wanted, auto&& record) {
        for (u32 i = 0; i < n;) {
            if (!wanted(items[i])) {
                ++i;
                continue;
            }
            u32 end = i + 1;
            while (end < n && wanted(items[end]) && items[end].slot == items[end - 1].slot + 1) ++end;
            record(items[i].slot, end - i);
            i = end;
        }
    };
    barrier(vk::PipelineStageFlagBits2::eConditionalRenderingEXT, vk::AccessFlagBits2::eConditionalRenderingReadEXT,
            vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite);
    for (u32 i = 0; i < n; ++i) {
        if (copied(items[i])) L::SkipCount(L::OccCopied);
        else if (items[i].query != 0) L::SkipCount(L::OccVisible);
        if (ended_here(items[i]) && o.seq[items[i].slot].begun != items[i].use) L::SkipCount(L::OccOtherUseReset);
    }
    runs(copied, [&](u32 at, u32 count) {
        c.copyQueryPoolResults(pool, at, count, words, u64(at) * sizeof(u32), sizeof(u32),
                               vk::QueryResultFlagBits::eWait);
    });
    runs([&](const Flush& f) { return !copied(f); }, [&](u32 at, u32 count) {
        c.fillBuffer(words, u64(at) * sizeof(u32), u64(count) * sizeof(u32), 1);
    });
    runs(ended_here, [&](u32 at, u32 count) {
        c.resetQueryPool(pool, at, count);
        for (u32 k = 0; k < count; ++k) o.seq[at + k] = {};
    });
    barrier(vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite,
            vk::PipelineStageFlagBits2::eConditionalRenderingEXT, vk::AccessFlagBits2::eConditionalRenderingReadEXT);
}

// FEAT-SGT-079 (free59, SHADGT_OCCLUSION_SEQ=2): the book itself runs where the commands are replayed: its slots
// taken (and flushed) in GPU order, the uses counted there.
void NativeRenderer::OcclusionReplayTake(OcclusionPredication& o, vk::CommandBuffer c, bool into_list) {
    if (!o.book.HasPending()) return;
    o.book.TakePending(o.replay_flushes);
    o.replay_items.clear();
    for (const auto& f : o.replay_flushes) {
        o.replay_items.push_back(OcclusionPredication::SeqFlush{
            f.slot, o.uses[f.slot], f.fill == OcclusionQueryBook::Fill::Query ? 1u : 0u});
    }
    OcclusionReplayFlush(o, c, into_list, u32(o.replay_items.size()), o.replay_items.data());
}

void NativeRenderer::RecordOcclusionTake() {
    const Stream& s = Ctx().stream;
    if (!occlusion || !s.list || s.rendering || s.hud) return;
    // A checkpointed entry (a query copy with no queries of its own: the stall book names it).
    const u32 none = 0;
    const std::array<u64, 6> note{reinterpret_cast<u64>(static_cast<VkQueryPool>(occlusion->pool)), 0, 0, 0, 0, 0};
    s.cmd.InvokeQueryItems<u32>(note, &none, 1,
                                [o = occlusion.get(), into_list = s.cmd.IntoList()](vk::CommandBuffer c, u32,
                                                                                    const u32*) {
        std::scoped_lock lock{o->seq_mutex};
        OcclusionReplayTake(*o, c, into_list);
    });
}
bool NativeRenderer::ContinueSmallParallelPass(const RenderState& target,u32 reason,bool safe) {
    auto* sidecar=FindParallelRuntime(this);
    if(!sidecar || !sidecar->active || sidecar->draw_stream)return false;
    auto& pass=*sidecar->active;
    if(!CanInlineContinuation(pass.draws.size(),ParallelSmallPassBatchEnabled(),sidecar->closing,
            Ctx().stream.rendering,Ctx().stream.render==target && pass.target==target,
            Ctx().stream.list==sidecar->active_list,Ctx().stream.cmd.Direct()==sidecar->active_cmd,
            r.scheduler.CurrentTick()==sidecar->epoch,safe))return false;
    // Trace state can change during preflight; an open scope would suppress
    // SceneTrace::Prepare at the common serial tail.
    if(!RytyGtsInRace() || r.FrameDumpActive() || SceneTrace::Id() || Native::GpuCheckpoints::Requested() ||
       GpuMarkers::On() || // DIAG-SGT-473
       !Native::Parallel::ValidatePass(pass))return false;
    sidecar->descriptor_updates.Flush(r.instance.GetDevice(),PendingDescriptorUpdates::EndPass);
    sidecar->FinishSerialEligibleRun();
    const auto draws=pass.draws.size();
    NATIVE_DIAGNOSTIC(++sidecar->pass_size_hist[std::min<std::size_t>(8,draws)]);
    u64 begin=0,end=0;const bool timed=ParallelGateDiagEnabled() && DescriptorThreadCpu100ns(begin);
    vk::Pipeline last{};
    ASSERT_MSG(Native::Parallel::RecordPassInline(Ctx().stream.cmd,r.instance,pass,Ctx().stream.dynamic,last),
               "parallel pass inline continuation failed");
    ASSERT_MSG(sidecar->sync_pins.Tag(sidecar->pin_slot,sidecar->epoch),"parallel synchronous owner pin failed");
    NATIVE_DIAGNOSTIC(++sidecar->synchronous);NATIVE_DIAGNOSTIC(++sidecar->inline_continuations);
    sidecar->pass_closure.Close(draws,false,reason);
    // Only graphics was bound by replay; preserve independent compute binding.
    Ctx().stream.pipelines.handles[0]=last;
    Ctx().stream.vertex_state_known=false;
    pass.draws.clear();sidecar->scratch_draws.swap(pass.draws);
    sidecar->pin_slot=Native::Parallel::SyncOwnerPins<>::Invalid;
    sidecar->active.reset();sidecar->lease.reset();
    if(timed && DescriptorThreadCpu100ns(end) && end>=begin) {
        NATIVE_DIAGNOSTIC(sidecar->coordinator_cpu_100ns+=end-begin);NATIVE_DIAGNOSTIC(++sidecar->coordinator_cpu_samples);
    }
    return true;
}

void NativeRenderer::BeginRendering(const RenderState& state) {
    Stream& s = Ctx().stream;
    if (s.rendering && s.render == state) {
        return;
    }
    EndRendering();
    // As Scheduler::BeginRendering.
    std::array<vk::RenderingAttachmentInfo, 8> colors;
    for (u32 i = 0; i < state.num_color_attachments; ++i) {
        const auto& cb = state.color_attachments[i];
        colors[i] = vk::RenderingAttachmentInfo{
            .imageView = cb.image_view,
            .imageLayout = cb.image_layout,
            .loadOp = cb.is_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
            .storeOp = vk::AttachmentStoreOp::eStore,
            .clearValue = vk::ClearValue{.color = vk::ClearColorValue{.uint32 = cb.clear_value}},
        };
    }
    const auto& db = state.depth_stencil_attachment;
    const bool read_only_depth = db.image_layout == vk::ImageLayout::eDepthStencilReadOnlyOptimal ||
                                 db.image_layout == vk::ImageLayout::eDepthReadOnlyOptimal;
    const vk::RenderingAttachmentInfo depth{
        .imageView = db.image_view,
        .imageLayout = db.image_layout,
        .loadOp = db.depth_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
        .storeOp = read_only_depth ? vk::AttachmentStoreOp::eNone : vk::AttachmentStoreOp::eStore,
        .clearValue = vk::ClearValue{.depthStencil = vk::ClearDepthStencilValue{
                                         .depth = std::bit_cast<float>(db.clear_value[0])}},
    };
    const vk::RenderingAttachmentInfo stencil{
        .imageView = db.image_view,
        .imageLayout = db.image_layout,
        .loadOp = db.stencil_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
        .storeOp = read_only_depth ? vk::AttachmentStoreOp::eNone : vk::AttachmentStoreOp::eStore,
        .clearValue = vk::ClearValue{.depthStencil =
                                         vk::ClearDepthStencilValue{.stencil = db.clear_value[1]}},
    };
    // FEAT-SGT-079 (free13): attachments whose fast clear the sequencer decides: the begin is a
    // command that takes the pending clears when it is replayed (in job order) and sets each one's
    // load op there; this draw's serial makes a pass begun again in the same draw get the same
    // answer.
    bool decided_later = false;
    for (u32 i = 0; i < state.num_color_attachments; ++i) {
        decided_later |= state.color_attachments[i].clear_meta != 0;
    }
    decided_later |= (db.has_depth || db.has_stencil) && db.clear_meta != 0 && !read_only_depth;
    if (decided_later) {
        struct Metas {
            std::array<u64, 8> color{};
            u64 depth = 0;
            u32 depth_if = 0;
        } metas;
        for (u32 i = 0; i < state.num_color_attachments; ++i) {
            metas.color[i] = state.color_attachments[i].clear_meta;
        }
        // A read-only depth pass cannot clear: it takes nothing (the clear stays pending).
        metas.depth = read_only_depth ? 0 : db.clear_meta;
        metas.depth_if = db.clear_if;
        const u32 count = state.num_color_attachments;
        const vk::Rect2D area{.offset = {0, 0}, .extent = {state.width, state.height}};
        const u32 layers = state.num_layers;
        const bool has_depth = db.has_depth, has_stencil = db.has_stencil;
        const u64 serial = t_clear_serial;
        const u64 job = ClearedMetaJob();
        if (!s.cmd.Ring()) SeqClearNoRing();
        // FEAT-SGT-079 (free25d): this begin had no checkpoint (free25 put one in beginRendering only): one
        // now, with its attachments; the load ops the sequencer decides are added where it is replayed.
        const u64 pass_note = s.cmd.PassBeginCheckpoint(
            vk::RenderingInfo{.renderArea = area,
                              .layerCount = layers,
                              .colorAttachmentCount = count,
                              .pColorAttachments = colors.data(),
                              .pDepthAttachment = has_depth ? &depth : nullptr,
                              .pStencilAttachment = has_stencil ? &stencil : nullptr},
            true);
        s.cmd.Invoke([this, colors, depth = vk::RenderingAttachmentInfo{depth},
                      stencil = vk::RenderingAttachmentInfo{stencil}, metas, count, area, layers, has_depth,
                      has_stencil, serial, job, pass_note](vk::CommandBuffer cmd) mutable {
            for (u32 i = 0; i < count; ++i) {
                if (metas.color[i] != 0 && SeqClearTake(metas.color[i], serial, job)) {
                    colors[i].loadOp = vk::AttachmentLoadOp::eClear;
                }
            }
            if (metas.depth != 0 && (has_depth || has_stencil) && SeqClearTake(metas.depth, serial, job)) {
                if (metas.depth_if & 1) depth.loadOp = vk::AttachmentLoadOp::eClear;
                if (metas.depth_if & 2) stencil.loadOp = vk::AttachmentLoadOp::eClear;
            }
            if (LostBook::on.load(std::memory_order_relaxed)) { // FEAT-SGT-079 (free15)
                bool cleared = depth.loadOp == vk::AttachmentLoadOp::eClear ||
                               stencil.loadOp == vk::AttachmentLoadOp::eClear;
                for (u32 i = 0; i < count; ++i) cleared |= colors[i].loadOp == vk::AttachmentLoadOp::eClear;
                LostBook::Add(cleared ? LostBook::PassClear : LostBook::PassLoad);
            }
            const vk::RenderingInfo info{
                .renderArea = area,
                .layerCount = layers,
                .colorAttachmentCount = count,
                .pColorAttachments = colors.data(),
                .pDepthAttachment = has_depth ? &depth : nullptr,
                .pStencilAttachment = has_stencil ? &stencil : nullptr,
            };
            LostBook::NotePassReplay(pass_note, info); // FEAT-SGT-079 (free25d)
            CmdBuf::CheckAttachments(info, CmdBuf::HandleAtReplay);
            cmd.beginRendering(info);
        });
        CmdBuf::CheckAttachments(vk::RenderingInfo{.colorAttachmentCount = count,
                                                   .pColorAttachments = colors.data(),
                                                   .pDepthAttachment = has_depth ? &depth : nullptr,
                                                   .pStencilAttachment = has_stencil ? &stencil : nullptr},
                                 0);
    } else {
    s.cmd.beginRendering(vk::RenderingInfo{
        .renderArea{.offset = {0, 0}, .extent = {state.width, state.height}},
        .layerCount = state.num_layers,
        .colorAttachmentCount = state.num_color_attachments,
        .pColorAttachments = colors.data(),
        .pDepthAttachment = db.has_depth ? &depth : nullptr,
        .pStencilAttachment = db.has_stencil ? &stencil : nullptr,
    });
    }
    s.rendering = true;
    s.render = state;
    ++s.pass_serial; // FEAT-SGT-089
    NATIVE_DIAGNOSTIC(++stats.passes);
}
#if !defined(NDEBUG)
void DiagNoteCmdBarrier(std::source_location where) {
    std::scoped_lock lock{g_drain_mutex};
    ++g_cmd_barriers;
    ++g_cmd_barrier_sites[ToDiagSite(where)];
}

void DiagNoteDispatch() {
    std::scoped_lock lock{g_drain_mutex};
    ++g_dispatches;
    if (g_last_work == 1) ++g_to_compute;
    g_last_work = 2;
}

void DiagNotePassEnd(std::source_location where) {
    std::scoped_lock lock{g_drain_mutex};
    ++g_pass_ends;
    ++g_pass_end_sites[ToDiagSite(where)];
    if (g_last_work == 2) ++g_to_graphics;
    g_last_work = 1;
}
#endif


void NativeRenderer::FlushFeedbackHold(void* stream) {
    Stream& s = *static_cast<Stream*>(stream);
    if (!s.fb_held) return;
    s.fb_held = false;
    s.cmd.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = static_cast<u32>(s.fb_restore.size()),
        .pImageMemoryBarriers = s.fb_restore.data(),
    });
}

void NativeRenderer::ReleaseFeedbackHold(Stream& s) {
    if (!s.fb_held) return;
    if (CommandRing* ring = s.cmd.Ring()) ring->SetPreRecord(nullptr, nullptr);
    FlushFeedbackHold(&s);
}

void NativeRenderer::GlobalBarrier(std::source_location where) {
    GlobalBarrierWith({}, where);
}

void NativeRenderer::GlobalBarrierWith(std::span<const vk::ImageMemoryBarrier2> images,
                                       [[maybe_unused]] std::source_location where) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::GlobalBarrier}; // DIAG-SGT-023
#if !defined(NDEBUG)
    {
        std::scoped_lock lock{g_barrier_stats_mutex};
        ++g_barrier_sites[where.line()];
        g_last_barrier_line = where.line();
        if (g_barrier_draw_rule) {
            ++g_barrier_draws[{g_barrier_draw_rule, g_barrier_draw_vs}];
            g_barrier_draw_rule = 0;
        }
    }
#endif
    Stream& s = Ctx().stream;
    EndRendering(0, where);
    ++s.resource_recording_serial;
    Native::LockTime::NoteOrdered(Native::LockTime::OrdGlobalBarrier); // FEAT-SGT-079 (ordered1)
    // PERF-SGT-447: nothing recorded into this list's ring since its last full barrier: that one
    // already ordered everything before it against everything after, so this would only make the
    // GPU stop once more (in GT7 races ~30 a frame: a dispatch's barrier straight before a region
    // snapshot's, a list's first barrier straight before a dispatch's). The bookkeeping below
    // still runs. Image barriers (layout changes) are always recorded. With the feedback merge
    // (RecordDraw) ~75 fewer barriers a frame, but no frame-time change could be measured: the GPU
    // is already idle at a repeated barrier (Tokyo replay, RTX 4070 laptop, in-run A/B over 6 min:
    // -0.14 +- 0.42 ms a frame).
    // SHADGT_NATIVE_SKIP_REPEAT_BARRIERS=0 records every one (and keeps a feedback draw's full
    // barrier and layout change apart, RecordDraw).
    static const bool skip_repeats = [] {
        const char* env = std::getenv("SHADGT_NATIVE_SKIP_REPEAT_BARRIERS");
        return !(env && env[0] == '0');
    }();
    CommandRing* const ring = s.cmd.Ring();
    const bool repeat = skip_repeats && images.empty() && ring && s.full_barrier_ring == ring &&
                        s.full_barrier_mark == ring->Recorded();
    Native::LockTime::NoteGlobalBarrier(!repeat); // FEAT-SGT-079 (stamps1): entered vs recorded
    if (!repeat) {
        const vk::MemoryBarrier2 barrier{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
        };
        s.cmd.pipelineBarrier2(vk::DependencyInfo{
            .memoryBarrierCount = 1,
            .pMemoryBarriers = &barrier,
            .imageMemoryBarrierCount = static_cast<u32>(images.size()),
            .pImageMemoryBarriers = images.data(),
        }, where);
    }
    GpuTimeMark(s); // DIAG-GT7-001
    s.full_barrier_ring = ring; // PERF-SGT-447
    if (ring) s.full_barrier_mark = ring->Recorded();
    // PERF-SGT-466
    s.written.Clear();
    s.buffers_written = false;
    s.attach_dirty.Clear();
    s.read.Clear();
    s.run_texels.Clear();
    NATIVE_DIAGNOSTIC(++stats.barriers);
    FlushWritebacks();
}

void NativeRenderer::PassBarrier(std::source_location where) {
    Stream& s = Ctx().stream;
    EndRendering(0, where);
    constexpr auto stages = vk::PipelineStageFlagBits2::eColorAttachmentOutput |
                            vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                            vk::PipelineStageFlagBits2::eLateFragmentTests;
    const vk::MemoryBarrier2 barrier{
        .srcStageMask = stages,
        .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite |
                         vk::AccessFlagBits2::eDepthStencilAttachmentWrite,
        .dstStageMask = stages,
        .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentRead |
                         vk::AccessFlagBits2::eColorAttachmentWrite |
                         vk::AccessFlagBits2::eDepthStencilAttachmentRead |
                         vk::AccessFlagBits2::eDepthStencilAttachmentWrite,
    };
    s.cmd.pipelineBarrier2(vk::DependencyInfo{
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &barrier,
    }, where);
    s.attach_dirty.Clear();
    NATIVE_DIAGNOSTIC(++stats.pass_barriers);
}

} // namespace Vulkan
