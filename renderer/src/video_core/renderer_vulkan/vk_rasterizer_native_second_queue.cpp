// SPDX-License-Identifier: GPL-2.0-or-later

// PERF-SGT-496 (SHADGT_ASYNC_COMPUTE): jobs of the game's compute queues on the card's second queue.
//
// The PS4 runs the jobs of its compute queues beside the draws. In the one queue the renderer had, they stood between them:
// GT7's depth grid (a command buffer of its own on its third compute ring) took 1.2 to 1.3 ms of the card's frame at Tokyo
// with no draw beside it. The card has a queue that computes only and runs beside the draws; such a job goes there.
//
// A job keeps its place among the main queue's jobs up to its own start: what it needs beforehand is recorded in the main
// list, and its list waits for that submission. From there on the game's own signals say who waits for it:
//  - a signal of a compute queue goes out once its jobs on the second queue are done as well;
//  - another queue whose wait such a signal ends (it need not have gone out yet) waits for the list on the card;
//  - a job of the same one of the game's queues that stays in the main list waits for that queue's jobs on the second one.
// The rest is the renderer's own doing, which the game knows nothing of: pages refreshed, regions replaced, bytes gathered and
// pictures uploaded in the main list wait for the lists that write there (AfterSide).
//
// The lanes of FEAT-GT7-300 (vk_rasterizer_native_async.cpp) take other jobs, whole queues of the game's: the particles, the
// culling, the rain. Theirs are lists of their own that go out before the next submission here, so none may wait for a list
// that is still open: that one waits for this submission, which waits for theirs. What would need it stays with the main queue
// (AsyncRangeOk, AsyncWriteOk). A lane waits for a list that went out where the game waits for its signal (AsyncAfterSide) and
// where the lane overwrites what the list may still read (AsyncWriteOk).

#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"

namespace Vulkan {

namespace {
// The jobs of GT7's depth grid, from its clear to the copy that the game's CPU waits for (PERF-SGT-284 knows the last eight).
// None uses a picture or the workgroups' shared memory.
constexpr std::array<u64, 12> DepthGridJobs{0x5ddb85fd, 0x5f72e714, 0xab2024b7, 0xbd4a8552, 0xf2ea55ae, 0x1efca59c,
                                            0x02fd4648, 0x1efe03c4, 0x929a4548, 0x580bb020, 0x496e23e1, 0xebdbf166};
/// Commands the main list has to hold to be sent by itself before a wait.
constexpr u32 WorthSending = 32;

bool IsGameComputeQueue(u32 guest_queue) {
    return guest_queue - 1 < 63; // 0: the draws' queue, ~0: not known
}
} // namespace

void NativeRenderer::InitSecondQueue() {
    const int wanted = SecondQueueMode();
    const vk::Queue queue = r.instance.GetSecondQueue();
    if (wanted == 0 || !queue) {
        return; // (no such queue: said as the device was made. None beside SHADGT_VR_PARTICLE_QUEUE=4, a test)
    }
    const char* const ruled_out = !r.scheduler.CommandThreadRing() || !RingEnabled() ? "the lists need the command thread"
                                  : r.instance.IsIntel()        ? "Intel GPUs record into the main command buffer"
                                  : !Common::BindlessOn()       ? "it needs bindless"
                                  : ParallelRecordingRequested() ? "SHADGT_PARALLEL_RECORDING is on"
                                  : GridVramMode() != 0         ? "SHADGT_GT7_GRID_VRAM keeps the grid with the main queue"
                                  : GpuMarkers::On() || Native::GpuCheckpoints::Requested() ? "GPU markers are on"
                                                                                            : nullptr;
    if (ruled_out) {
        LOG_WARNING(Render_Vulkan, "PERF-SGT-496: SHADGT_ASYNC_COMPUTE not used: {}", ruled_out);
        return;
    }
    // SHADGT_ASYNC_PROGRAMS=<hex>[,...]: these programs instead; =all: every one that uses no picture.
    second.programs.assign(DepthGridJobs.begin(), DepthGridJobs.end());
    if (const char* env = std::getenv("SHADGT_ASYNC_PROGRAMS"); env && *env) {
        second.grid_only = false;
        second.programs.clear();
        for (const char* at = env; *at && std::string_view{env} != "all";) {
            char* end = nullptr;
            const u64 value = std::strtoull(at, &end, 16);
            if (end == at) {
                break;
            }
            second.programs.push_back(value);
            at = *end == ',' ? end + 1 : end;
        }
    }
    r.scheduler.UseSecondQueue(queue);
    second.timeline = device->ImportFence(
        reinterpret_cast<u64>(static_cast<VkSemaphore>(r.scheduler.SideSemaphore()->Handle())));
    // What the device frees by tick may be used by a list on the second queue as well.
    device->UseExternalTimeline(timeline.get(), [this] { return r.scheduler.CurrentTick(); }, [this] {
        Semaphore* const main = r.scheduler.GetWorkSemaphore();
        main->Refresh();
        return main->KnownGpuTick();
    });
    r.scheduler.SetSubmittedCallback([this](u64 tick) { SideSubmitted(tick); });
    if (wanted == 2) {
        r.scheduler.MeasureCard();
    }
    second.mode = wanted;
    second.on = wanted == 1;
    LOG_WARNING(Render_Vulkan, "PERF-SGT-496 (SHADGT_ASYNC_COMPUTE={}): {} of the game's compute queues run on the card's "
                               "compute-only queue (family {}){}",
                wanted, second.programs.empty() ? std::string{"all jobs without pictures"}
                                                : fmt::format("the jobs of {} programs", second.programs.size()),
                r.instance.GetAsyncComputeFamily(), wanted == 2 ? ", in turns of 16 frames" : "");
}

bool NativeRenderer::SideTakes(const ComputePipeline& pipeline) const {
    if (!second.on || in_async || !IsGameComputeQueue(AmdGpu::t_guest_dispatch.queue) || AsyncQueueNow() != 0) {
        return false; // (a lane's queue: with the main queue what the lane leaves)
    }
    const auto& cs = pipeline.GetStage(Shader::SwStage::Compute);
    if (!second.programs.empty() && std::ranges::find(second.programs, cs.pgm_hash) == second.programs.end()) {
        return false;
    }
    // The grid's last job is a plain copy that the game uses in other calls, too: seven times in one on another of its compute
    // queues, between jobs that stay here. At Tokyo (paused) the main queue waited twice a frame for those copies. So it goes
    // only after jobs of the same queue that did.
    if (second.grid_only && cs.pgm_hash == DepthGridJobs.back() && second.last_of[AmdGpu::t_guest_dispatch.queue] == 0) {
        return false;
    }
    // Pictures belong to the graphics family, and one buffer holds the shared memory of all workgroups.
    return cs.images.empty() && cs.samplers.empty() &&
           std::ranges::none_of(cs.buffers, [](const auto& desc) {
               return desc.buffer_type == Shader::BufferType::SharedMemory;
           }) &&
           pipeline.Handle() && !CpuWriteback() && !r.FrameDumpActive() && !SceneTrace::Id() && !Scheduler::ThreadRing();
}

void NativeRenderer::SwapList(Stream& a, Stream& b) {
    // What describes the command list. What keeps memory alive, and the upload memory, stays with the main stream.
    std::swap(a.list, b.list);
    std::swap(a.cmd, b.cmd);
    std::swap(a.rendering, b.rendering);
    std::swap(a.pipelines, b.pipelines);
    std::swap(a.bind, b.bind);
    std::swap(a.binding_commands_stale, b.binding_commands_stale);
    std::swap(a.written, b.written);
    std::swap(a.buffers_written, b.buffers_written);
    std::swap(a.attach_dirty, b.attach_dirty);
    std::swap(a.read, b.read);
    std::swap(a.level_run, b.level_run);
    std::swap(a.run_program, b.run_program);
    std::swap(a.run_commands, b.run_commands);
    std::swap(a.run_queue, b.run_queue);
    std::swap(a.run_serial, b.run_serial);
    std::swap(a.run_texels, b.run_texels);
    std::swap(a.sky_faces, b.sky_faces);
    std::swap(a.sky_cube, b.sky_cube);
    std::swap(a.cube_run, b.cube_run);
    std::swap(a.resource_recording_serial, b.resource_recording_serial);
    std::swap(a.full_barrier_mark, b.full_barrier_mark);
    std::swap(a.full_barrier_ring, b.full_barrier_ring);
    std::swap(a.commands, b.commands);
    std::swap(a.gpu_timing, b.gpu_timing);
    a.lds_readers.swap(b.lds_readers);
    std::swap(a.lds_bytes, b.lds_bytes);
    std::swap(a.hud, b.hud);
}

void NativeRenderer::SideEnter() {
    auto& c = Ctx();
    auto& side = c.side;
    // A layout change the main list holds back is recorded before the ring's next command, whichever list that is for.
    ReleaseFeedbackHold(c.stream);
    const bool begins = !side.open;
    if (begins) {
        CommandRing* const ring = r.scheduler.CommandThreadRing();
        Stream& s = side.state;
        s.list = device->AcquireDeferredCommandList(ring, true);
        ASSERT_MSG(s.list, "PERF-SGT-496: no list for the second queue");
        side.value = second.last = r.scheduler.BeginSide();
        side.open = true;
        s.list->Begin();
        s.cmd = CmdBuf{ring, reinterpret_cast<const vk::CommandBuffer*>(s.list->NativeHandleSlot())};
        s.rendering = false;
        s.pipelines.Invalidate();
        s.commands = 0;
        s.run_program = 0;
        s.run_queue = ~0u;
        s.run_texels.Clear();
        s.full_barrier_mark = ~u64{0};
        s.fills.mark = ~u64{0};
        s.hud = true; // no occlusion query is copied in it
        ++second.counts.lists;
        ++second.frame_lists;
    }
    SwapList(c.stream, side.state);
    side.held_writebacks.swap(writebacks);
    side.inside = true;
    if (begins) {
        GlobalBarrier(); // after the lists before it on this queue (the submission it waits for is ordered by that wait)
    }
}

void NativeRenderer::SideLeave() {
    auto& side = Ctx().side;
    SwapList(Ctx().stream, side.state);
    side.held_writebacks.swap(writebacks); // (its jobs store no picture: nothing came meanwhile)
    side.inside = false;
}

void NativeRenderer::SideNote(const DrawBindings& b) {
    const u64 value = Ctx().side.value;
    second.last_of[AmdGpu::t_guest_dispatch.queue] = value;
    for (const auto& [address, size] : b.gpu_writes) {
        if (size != 0) {
            // Whole pages: the write-backs compare and the refreshes copy by the page.
            second.writes.Note(Common::AlignDown(address, 4096), Common::AlignUp(address + size, 4096), value);
        }
    }
    ++second.counts.jobs;
}

void NativeRenderer::SideSubmitted(u64 tick) {
    std::scoped_lock lock{mutex};
    auto& side = Ctx().side;
    if (!side.open || tick != r.scheduler.SideTick()) {
        // (Open all the same: another thread's submission, whose tick was taken before the list began. The next one takes it.)
        if (!second.writes.Empty()) {
            SideDone(second.last); // the ranges written are looked through at every refresh: gone as soon as they may
        }
        return;
    }
    ASSERT_MSG(!side.inside, "PERF-SGT-496: submitted in the middle of a job of the second queue");
    Stream& s = side.state;
    s.list->End();
    r.scheduler.SubmitSide(reinterpret_cast<const vk::CommandBuffer*>(s.list->NativeHandleSlot()), tick, side.value);
    device->MarkExecuted(s.list, {second.timeline.get(), side.value});
    LeaveBindPart(s, tick);
    s.list = nullptr;
    s.cmd = CmdBuf{};
    side.open = false;
}

bool NativeRenderer::SideDone(u64 value) {
    Semaphore* const at = r.scheduler.SideSemaphore();
    if (!at->IsFree(value)) {
        at->Refresh();
        if (!at->IsFree(value)) {
            return false;
        }
    }
    second.writes.Forget(at->KnownGpuTick());
    return true;
}

void NativeRenderer::SendSide() {
    ++second.counts.sent;
    if (r.deferred_unflushed.load(std::memory_order_acquire)) {
        r.FlushDeferredFences();
    } else {
        r.scheduler.Flush();
    }
}

void NativeRenderer::MainJobAfterSide(u32 guest_queue) {
    if (Ctx().side.open) {
        SendSide();
    }
    if (!IsGameComputeQueue(guest_queue)) {
        return;
    }
    if (const u64 value = std::exchange(second.last_of[guest_queue], 0); value != 0) {
        second.counts.done += SideDone(value);
        MainWaits(value, SecondQueue::SameQueue);
    }
}

void NativeRenderer::MainAfterSide(u64 value) {
    std::scoped_lock lock{mutex};
    if (value == 0) {
        return;
    }
    if (Ctx().side.open) {
        SendSide();
    }
    if (SideDone(value)) {
        ++second.counts.done;
        return;
    }
    // What the main list holds so far does not have to wait: it goes first, unless it is hardly anything.
    if (Ctx().stream.list && Ctx().stream.commands >= WorthSending) {
        r.scheduler.Flush();
    }
    MainWaits(value, SecondQueue::Signal);
}

u64 NativeRenderer::SideOf(u32 guest_queue) {
    if (second.mode == 0) {
        return 0;
    }
    std::scoped_lock lock{mutex};
    const u64 value = IsGameComputeQueue(guest_queue) ? second.last_of[guest_queue] : second.last;
    return value != 0 && !SideDone(value) ? value : 0;
}

bool NativeRenderer::SideStillWrites(VAddr begin, VAddr end) {
    if (second.writes.Empty()) {
        return false;
    }
    const u64 value = second.writes.Over(begin, end);
    return value != 0 && !SideDone(value);
}

void NativeRenderer::AfterSideWrites(VAddr begin, VAddr end, SecondQueue::Why why) {
    auto& side = Ctx().side;
    if (side.open && second.writes.Over(begin, end) == side.value) {
        if (in_async) { // (a lane's job, which such a write keeps out before it is bound)
            ++second.counts.late;
            return;
        }
        // The open list writes there, and the main list goes first: the copy being made now would miss that.
        if (!side.preparing) {
            ++second.counts.late; // a main job never finds a list open (MainJob)
            if (why == SecondQueue::Picture) {
                return; // (the caller goes on recording into the main list)
            }
        }
        SendSide();
        MainWaits(side.value, why);
        return;
    }
    MainWaits(second.writes.Over(begin, end), why);
}

void NativeRenderer::MainWaits(u64 value, SecondQueue::Why why) {
    if (value != 0 && !SideDone(value)) {
        ++second.counts.waits[why];
        if (in_async) {
            async_side_wait = std::max(async_side_wait, value);
            return;
        }
        r.scheduler.WaitForSide(value);
    }
}

void NativeRenderer::RefreshAfterSide(std::span<const VAddr> pages) {
    // A page the open list writes, refreshed for that list's own next job: the copy runs before the list, which then finds the
    // CPU's bytes as if they had been written a little earlier. Only the lists sent before it count.
    const auto& side = Ctx().side;
    const u64 before = side.open ? side.value : ~u64{0};
    if (second.writes.Over(pages.front(), pages.back() + 4096, before) == 0) {
        return;
    }
    u64 value = 0;
    for (const VAddr page : pages) {
        value = std::max(value, second.writes.Over(page, page + 4096, before));
    }
    MainWaits(value, SecondQueue::Refresh);
}

void NativeRenderer::RefreshRegionAfterSide(Region& region, VAddr address, u64 size) {
    if (!second.writes.Empty() && size != 0) {
        SortRegionWrites();
        // The pages RefreshRegion is about to take.
        auto& dirty = region.dirty_pages;
        if (!region.dirty_sorted) {
            std::ranges::sort(dirty);
            dirty.erase(std::unique(dirty.begin(), dirty.end()), dirty.end());
            region.dirty_sorted = true;
        }
        const auto first =
            std::lower_bound(dirty.begin(), dirty.end(), Common::AlignDown(std::max(address, region.begin), 4096));
        const auto last = std::lower_bound(first, dirty.end(), std::min(region.end, address + size));
        if (first != last) {
            RefreshAfterSide({first, last});
        }
    }
    RefreshRegion(region, address, size);
}

void NativeRenderer::WritebacksAfterSide(DrawBindings& b) {
    if (!second.writes.Empty()) {
        for (const auto& [address, size] : b.gpu_writes) {
            WriteAfterSide(address, size);
        }
    }
    WritebacksBefore(b);
}

void NativeRenderer::SecondQueueFrame() {
    if (second.mode == 0) {
        return;
    }
    // The frame that ends: how long its lists kept the game's signals waiting. (A turn's first frames still have the last lists of
    // the turn before.)
    const double signal_ms = r.scheduler.TakeSideSignalMs();
    const u64 made = std::exchange(second.frame_lists, 0);
    if (second.turn_frame >= AmdGpu::FrameTurns::Settle) {
        second.waited[second.arm].ms += signal_ms;
        second.waited[second.arm].lists += made;
    }
    const auto now = std::chrono::steady_clock::now();
    second.arm = second.turns.Begin(frame, now);
    second.turn_frame = frame % SecondQueue::TurnFrames;
    second.on = second.mode == 1 || second.arm != 0;
    r.scheduler.SetCardMark(frame, second.turn_frame >= AmdGpu::FrameTurns::Settle ? second.arm : CardTime::NotCounted);
    const auto arms = second.turns.Take(now, std::chrono::seconds{10});
    if (!arms) {
        return;
    }
    const auto c = std::exchange(second.counts, {});
    const auto waited = std::exchange(second.waited, {});
    const auto& main = (*arms)[0];
    const auto& beside = (*arms)[1];
    const std::string frames =
        second.mode == 2
            ? fmt::format("ms a frame (frames; ms of the card's work for the main queue): all on the main queue {:.3f} ({}; {:.3f}), "
                          "with the second queue {:.3f} ({}; {:.3f})",
                          main.Mean(), main.frames, r.scheduler.TakeCardMs(0), beside.Mean(), beside.frames, r.scheduler.TakeCardMs(1))
            : fmt::format("{:.3f} ms a frame ({} frames)", (main.ms + beside.ms) / double(std::max<u64>(main.frames + beside.frames, 1)),
                          main.frames + beside.frames);
    u64 waits = 0;
    for (const u64 n : c.waits) {
        waits += n;
    }
    const double signals = (waited[0].ms + waited[1].ms) / double(std::max<u64>(waited[0].lists + waited[1].lists, 1));
    LOG_WARNING(Render_Vulkan,
                "PERF-SGT-496 in 10 s: {}; {} lists with {} jobs on the second queue, {} sent for a main job; the main queue waited "
                "for one {} times (signal {}, same queue {}, refresh {}, region {}, gather {}, picture {}, write {}), {} were done already; the "
                "game's signals waited {:.2f} ms a list for the second queue; "
                "main jobs that found one open (must be 0): {}",
                frames, c.lists, c.jobs, c.sent, waits, c.waits[SecondQueue::Signal], c.waits[SecondQueue::SameQueue],
                c.waits[SecondQueue::Refresh], c.waits[SecondQueue::Replace], c.waits[SecondQueue::Gather],
                c.waits[SecondQueue::Picture], c.waits[SecondQueue::Write], c.done, signals, c.late);
}
} // namespace Vulkan
