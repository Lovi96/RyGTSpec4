// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GT7-300: the compute lists that run on the card's own compute queue (vk_async_compute.h).
#include "ryty_gpu/native/cascade_side.h"
#include "ryty_gpu/ryty_vr.h"
#include "ryty_gpu/ryty_vr_ab.h"
#include "ryty_gpu/ryty_vr_times.h"
#include <cstring>
#include <map>
#include <string>
#include "video_core/amdgpu/guest_dispatch.h"
#include "video_core/renderer_vulkan/gpu_markers.h"
#include "video_core/renderer_vulkan/vk_async_compute.h"
#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"

namespace Vulkan {

namespace {
// The guest's queues (vqid + 1) that may go there, by hand; 0: the particles' ring, whose four answers a
// frame GT7's job chain waits for one after the other.
u32 AsyncQueues() {
    static const u32 mask = [] {
        const char* env = std::getenv("SHADGT_ASYNC_QUEUES");
        return env && *env ? u32(std::strtoul(env, nullptr, 0)) : 0u;
    }();
    return mask;
}

/// The particles' ring: its number changes between starts (4 or 5) and between menus and races, so it is
/// the queue that last ran the ring's first program.
std::atomic<u32> g_ring{0};
constexpr u64 kRingProgram = 0xe91f7a6f;
/// PERF-GT7-399: a second queue the same job chain waits for, found by its only program.
std::atomic<u32> g_second_ring{0};
constexpr u64 kSecondProgram = 0x1c0f802e;
bool SecondRing() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_VR_SECOND_RING");
        return !(env && env[0] == '0');
    }();
    return on;
}

/// PERF-GT7-756 (SHADGT_VR_CULL_QUEUE=0: off): the queue GT7 culls its instances on, found by its first program. Its
/// rounds only store buffers: 0.5 to 1 ms a picture the graphics stood still for. Not one of guest_queues: its labels
/// keep their order with the graphics' (PERF-GT7-723).
constexpr u64 kCullProgram = 0x5972569e;
bool CullQueue() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_VR_CULL_QUEUE");
        return !(env && env[0] == '0');
    }();
    return on;
}

/// PERF-SGT-500: the first program of GT7's depth grid; it clears the lists. Its ring runs nothing but the grid and what the
/// game does with its answer.
constexpr u64 kGridProgram = 0x5ddb85fd;

/// Compared within a run (RYGT_VR_AB=c): on the other side its work goes with the graphics, and is noted there.
bool QueueRests(u32 queue) {
    return !RytyVr::Ab::Side('c') && queue == AsyncCompute::cull_queue.load(std::memory_order_relaxed);
}

u32 CurrentAsyncQueue() {
    const u32 queue = AmdGpu::t_guest_queue;
    if (queue == AsyncCompute::RainLane || queue == AsyncCompute::GridLane) {
        return queue;
    }
    if (AsyncQueues() == 0) {
        return queue == g_ring.load(std::memory_order_relaxed) ||
                       queue == g_second_ring.load(std::memory_order_relaxed) ||
                       queue == AsyncCompute::cull_queue.load(std::memory_order_relaxed)
                   ? queue
                   : 0;
    }
    return queue < 32 && (AsyncQueues() >> queue & 1) ? queue : 0;
}

/// Only while a race or a replay runs (in the headset: in stereo): in the menus the queues carry other programs, with pictures.
/// What a queue leaves with the graphics is noted all the time (async_after), so this may change at any point.
bool AsyncOn() {
    return AsyncCompute::enabled.load(std::memory_order_relaxed) && !AsyncCompute::resting.load(std::memory_order_relaxed) &&
           RytyVr::SceneRuns();
}

/// PERF-SGT-500: the lane of the depth grid for a job of its ring that does not go there now, else 0: where the main list has
/// it is noted all the same, for the first one that does.
u32 GridRing() {
    const u32 queue = AmdGpu::t_guest_queue;
    return queue != 0 && queue == AsyncCompute::grid_ring.load(std::memory_order_relaxed) ? AsyncCompute::GridLane : 0;
}
} // namespace

bool AsyncCompute::GridLaneOn() {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_GRID_LANE");
        return !(env && env[0] == '0') && !RytyVr::Requested(); // (not tried in a headset)
    }();
    return on;
}

bool AsyncCompute::GridLaneChecked() {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_GRID_LANE");
        return env && env[0] == '2';
    }();
    return on;
}

void NativeRenderer::StartAsync() {
    if (AsyncCompute::Asked() == '0' || !r.instance.GetAsyncComputeQueue() ||
        !r.scheduler.CommandThreadRing() || ParallelRecordingRequested() || CpuWriteback()) {
        return;
    }
    async = std::make_unique<AsyncCompute>(r.instance, *r.scheduler.GetWorkSemaphore());
    async_same_queue = async->SameQueue();
    if (!async_same_queue) r.scheduler.lanes_timeline.store(&async->Timeline(), std::memory_order_release); // PERF-GT7-852
    if (!async_same_queue) PerFrameShadow::lane = r.scheduler.LaneRing(); // PERF-GT7-832
    if (const char* hold = std::getenv("SHADGT_HOLD_LISTS"); async_same_queue && hold) {
        r.scheduler.HoldLists(std::strtoull(hold, nullptr, 10));
    }
    async_timeline = device->ImportFence(
        reinterpret_cast<u64>(static_cast<VkSemaphore>(async->Timeline().Handle())));
    // Never mistaken for one of the main stream's.
    Stream& s = Ctx().async_stream;
    s.serial = s.upload_incarnation = s.resource_recording_serial = u64{1} << 40;
    LOG_WARNING(Render_Vulkan,
                "FEAT-GT7-300: guest compute queues {:#x} (0: the particles' ring) may use the card's compute queue",
                AsyncQueues());
}

/// PERF-GT7-321 (SHADGT_VR_PARTICLE_QUEUE=2): the frames take turns, so that both ways are measured in one run. What a queue
/// leaves with the graphics is noted all the time (async_after), so the turns may change between any two jobs.
void NativeRenderer::AsyncTurnsFrame() {
    if (!async || AsyncCompute::Asked() != '2') {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    AsyncCompute::resting.store(async_turns.Begin(frame, now) == 0, std::memory_order_relaxed);
    if (const auto arms = async_turns.Take(now, std::chrono::seconds{10})) {
        LOG_WARNING(Render_Vulkan, "PERF-GT7-321 in 10 s: ms a frame (frames): all on the graphics queue {:.3f} ({}), with the lanes on "
                                   "the compute queue {:.3f} ({})",
                    (*arms)[0].Mean(), (*arms)[0].frames, (*arms)[1].Mean(), (*arms)[1].frames);
    }
}

void NativeRenderer::NoteRegionCopy(VAddr begin, VAddr end) {
    if (!async || in_async) {
        return;
    }
    if (async_region_copies.size() >= 256) {
        std::erase_if(async_region_copies,
                      [&](const RegionCopy& copy) { return r.scheduler.IsFree(copy.tick); });
    }
    async_region_copies.push_back({r.scheduler.CurrentTick(), begin, end});
}

/// Whether work over this range may go beside the graphics work, after graphics value `wait`: no
/// picture still has to go back there, and the list being recorded brings no copy of it up to date.
bool NativeRenderer::AsyncRangeOk(VAddr address, u64 size, u64& wait) {
    if (size == 0) {
        return true;
    }
    if (const Region* region = RegionOver(address, size)) {
        if (SideStillWrites(address, address + size)) { // PERF-SGT-496: the CPU's pages could not be copied in behind that list
            async_why = "the second queue writes there";
            ++async_stats.region;
            return false;
        }
        if (address < region->begin || address + size > region->end) {
#ifdef RYGT_VR_DEV
            if (static u32 shown = 0; shown++ % 500 < 6) {
                std::fprintf(stderr, "[ring] grow %llx +%llx region %llx..%llx frame %llu\n", (unsigned long long)address, (unsigned long long)size, (unsigned long long)region->begin, (unsigned long long)region->end, (unsigned long long)frame);
            }
#endif
            async_why = "a region would grow";
            ++async_stats.region; // it would be merged, with what the graphics list writes to it
            return false;
        }
        for (const auto& copy : async_region_copies) {
            if (address < copy.end && copy.begin < address + size &&
                !r.scheduler.IsOwnDone(copy.tick)) {
                if (copy.tick >= r.scheduler.CurrentTick()) {
                    async_why = "a copy being recorded";
                    ++async_stats.copies;
                    return false;
                }
                wait = std::max(wait, copy.tick);
            }
        }
    }
    // PERF-GT7-720: whole pages, as they are copied in: a held picture is not copied over them later.
    const bool held = HeldDownloadsOn();
    const VAddr from = held ? Common::AlignDown(address, 4096) : address;
    const VAddr to = held ? Common::AlignUp(address + size, 4096) : address + size;
    const auto over = [&](const Native::ImageEntry* entry) {
        const VAddr begin = entry->info.guest_address;
        return to > begin && begin + entry->info.guest_size > from;
    };
    if (std::ranges::any_of(writebacks, over) || std::ranges::any_of(frame_writebacks, over)) {
        async_why = "a picture goes back there";
        ++async_stats.writeback;
        return false;
    }
    return true;
}

/// GT7's labels order the ring's work with the graphics work, but a frame's end may be told before the
/// card has drawn it (SHADGT_VR_LATE_COMPLETION) and end-of-pipe labels are signalled early (FIX-126):
/// what the ring overwrites may still be read. Memory of one frame only comes back when the card is
/// done with it; the rest is remembered here.
void NativeRenderer::NoteGraphicsUseIn(VAddr address, u64 size) {
#ifdef RYGT_VR_DEV
    static const bool lose = [] { // DIAG-GT7-890: RYGT_TEST_USE_CHECK=lose forgets every eighth note, to see the check report it
        const char* const env = std::getenv("RYGT_TEST_USE_CHECK");
        return env && env[0] == 'l';
    }();
    if (static u32 n = 0; lose && ++n % 8 == 0) return;
#endif
    if (size > (1ull << 30)) {
        return; // an unbounded descriptor says nothing
    }
    if (size > (64ull << 20)) { // PERF-GT7-888: GT7's rain binds 77 to 85 MB over the culling's block: only what lies in the lanes' lists
#ifdef RYGT_VR_DEV
        static u64 wide = 0, since = frame;
        ++wide;
        if (frame >= since + 600) {
            std::fprintf(stderr, "[usecheck] %.2f wide reads a frame, the last %llx+%llx\n", wide / double(frame - since), (unsigned long long)address, (unsigned long long)size);
            wide = 0, since = frame;
        }
#endif
        for (size_t i = 0; i < async_ranges.size(); ++i) {
            auto& range = async_ranges[i];
            if (range.exact || address >= range.end || range.begin >= address + size) continue; // (the depth grid's: the read only spans them)
            range.used = r.scheduler.CurrentTick();
            if (ExactUses()) NoteUse(std::max(address, range.begin), std::min(address + size, range.end));
        }
        return;
    }
    const bool grids = CurrentAsyncQueue() == AsyncCompute::GridLane || GridRing() != 0;
    bool meets = false;
    for (auto& range : async_ranges) {
        if (address < range.end && range.begin < address + size) {
            range.used = r.scheduler.CurrentTick();
            meets = true;
            if (range.exact && !grids && !std::exchange(range.shared, true)) {
                LOG_INFO(Render_Vulkan, "PERF-SGT-500: {:#x}+{:#x} is used outside the depth grid, which writes {:#x} to {:#x}: checked by blocks again",
                            address, size, range.begin, range.end);
            }
        }
    }
    if (meets && ExactUses()) NoteUse(address, address + size);
}

#ifdef RYGT_VR_DEV
static bool UseCheckOn() {
    static const bool on = std::getenv("RYGT_TEST_USE_CHECK") != nullptr;
    return on;
}

struct BoundUse {
    VAddr begin, end;
    u64 tick, program;
};
static std::vector<BoundUse> bound_uses; // DIAG-GT7-890

void NativeRenderer::CheckUse(VAddr address, u64 size, u64 program) {
    if (!UseCheckOn() || in_async || address >= async_highest || address + size <= async_lowest) return;
    const u64 tick = r.scheduler.CurrentTick();
    for (const auto& range : async_ranges) {
        const VAddr begin = std::max(address, range.begin), end = std::min(address + size, range.end);
        if (begin >= end) continue;
        if (bound_uses.size() >= 20000) std::erase_if(bound_uses, [&](const BoundUse& use) { return r.scheduler.IsFree(use.tick); });
        if (std::ranges::none_of(bound_uses, [&](const BoundUse& use) { return use.begin == begin && use.end == end && use.tick == tick; })) {
            bound_uses.push_back({begin, end, tick, program});
        }
    }
}
#endif

bool NativeRenderer::ExactUses() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_VR_EXACT_USES");
        return !(env && env[0] == '0');
    }();
    return on && Common::VrAsked(); // FIX-GT7-911: on a monitor planned buffers are bound without a note, the block rule covers them
}

bool NativeRenderer::UsesByList() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_VR_USE_LISTS");
        return !(env && env[0] == '0');
    }();
    // On a monitor planned buffers are bound without a note, and a second queue may split a list while a job is bound.
    return on && Common::VrAsked() && RytyVr::Ab::Side('e');
}

void NativeRenderer::NoteUseFrame() {
    if (async_use_frames[0].first != frame || async_use_frames[0].second == 0) {
        std::ranges::move_backward(async_use_frames.begin(), async_use_frames.end() - 1, async_use_frames.end());
        async_use_frames[0] = {frame, r.scheduler.CurrentTick()};
    }
}

u64 NativeRenderer::UseTick(u64 of_frame) const {
    u64 tick = r.scheduler.CurrentTick();
    for (const auto& [at, first] : async_use_frames) { // newest first: ends at the oldest one after that frame
        if (first == 0 || at <= of_frame) break;
        tick = first;
    }
    return tick;
}

/// PERF-GT7-882 (SHADGT_VR_USE_TABLE=0: off): room for four times as many uses, and one too many joins its nearest. Before, some dry starts of
/// SUGO filled the 256, and the first entry grew over 60 GB: nearly each culling job met it and went with the graphics. (Joining all that touch
/// cost 3.8 % a job.)
static bool WideUseTable() {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_VR_USE_TABLE");
        return !(env && env[0] == '0');
    }();
    return on;
}

void NativeRenderer::NoteUse(VAddr begin, VAddr end) {
    NoteUseFrame();
    AsyncUse* spare = nullptr;
    const bool wide = WideUseTable();
    for (AsyncUse& use : async_uses) {
        if (use.begin == begin) {
            if (use.frame != frame && r.scheduler.IsFree(UseTick(use.frame))) use.end = end;
            use.end = std::max(use.end, end);
            use.frame = frame;
            use.used = r.scheduler.CurrentTick();
            return;
        }
        if (!spare && use.frame != frame && r.scheduler.IsFree(UseTick(use.frame))) spare = &use;
    }
    if (spare) {
        *spare = {begin, end, frame, r.scheduler.CurrentTick()};
    } else if (async_uses.size() < (wide ? 1024 : 256)) {
        async_uses.push_back({begin, end, frame, r.scheduler.CurrentTick()});
    } else { // no room: one that holds both
        const auto grown = [&](const AsyncUse& use) { return (std::max(use.end, end) - std::min(use.begin, begin)) - (use.end - use.begin); };
        AsyncUse& use = wide ? *std::ranges::min_element(async_uses, {}, grown) : async_uses.front();
        use = {std::min(use.begin, begin), std::max(use.end, end), frame, r.scheduler.CurrentTick()};
#ifdef RYGT_VR_DEV
        if (static u64 full = 0; full++ % 5000 == 0) {
            std::fprintf(stderr, "[use] table full, %llu times (%s, %zu entries): one is now %llu KB long\n", (unsigned long long)full, wide ? "new" : "old", async_uses.size(),
                         (unsigned long long)((use.end - use.begin) >> 10));
        }
#endif
    }
}

bool NativeRenderer::AsyncWriteOk(VAddr address, u64 size, u64& wait) {
    if (InPerFrameMemory(address, size)) {
        return true;
    }
    return CurrentAsyncQueue() == AsyncCompute::GridLane ? AsyncExactOk(address, size, wait) : AsyncBlocksOk(address, size, wait);
}

/// A place written for the first time: who used it is not known, so this time the job goes with the graphics.
void NativeRenderer::AddAsyncRange(VAddr begin, VAddr end, bool exact) {
    if (async_ranges.size() >= 48) {
        async_ranges.erase(std::ranges::find(async_ranges, false, &AsyncRange::exact)); // (few are, and those stay)
    }
    async_ranges.push_back({begin, end, r.scheduler.CurrentTick(), exact});
    async_lowest = std::min(async_lowest, begin);
    async_highest = std::max(async_highest, end);
    async_blocks = {}; // PERF-GT7-766
    for (const auto& range : async_ranges) {
        const u64 first = range.begin >> AsyncBlockShift, last = (range.end - 1) >> AsyncBlockShift;
        if (last - first >= 4095) {
            async_blocks.fill(~u64{0});
            break;
        }
        for (u64 block = first; block <= last; ++block) {
            async_blocks[(block >> 6) & 63] |= u64{1} << (block & 63);
        }
    }
    async_why = "a range written for the first time";
    ++async_stats.held;
}

/// PERF-SGT-500: the depth grid writes to a few places that stay where they are and that only its own jobs use, as far as was ever
/// seen. But some have a neighbour of the graphics' in the same 256 KB (16 bytes, 256 bytes further on, for one). By blocks its
/// jobs waited for the last picture's work on that, and in every seventh picture the whole call went with the graphics. So here to
/// the byte, until something else uses the place: then by blocks again. A draw that remembers its buffers is not noted each time
/// (BufferBindMemo), but once: each new place makes them all look again. With another race come other places, and the game has
/// the old ones for something else: what the grid has not written to for a while is forgotten.
bool NativeRenderer::AsyncExactOk(VAddr address, u64 size, u64& wait) {
    constexpr u64 AWhile = 1000; // pictures
    const VAddr end = address + size;
    const auto old = [&](const AsyncRange& range) { return range.exact && range.written + AWhile < frame; };
    const auto at = std::ranges::find_if(async_ranges, [&](const AsyncRange& range) {
        return range.exact && !old(range) && range.begin <= address && end <= range.end;
    });
    if (at == async_ranges.end()) {
        std::erase_if(async_ranges, old);
        if (std::ranges::count(async_ranges, true, &AsyncRange::exact) >= 16) {
            return AsyncBlocksOk(address, size, wait);
        }
        ++buffer_generation;
        ++buffer_hard_generation;
        AddAsyncRange(address, end, true);
        async_ranges.back().written = frame;
        return false;
    }
    at->written = frame;
    if (at->shared) {
        return AsyncBlocksOk(address, size, wait);
    }
    if (r.scheduler.IsFree(at->used)) {
        return true;
    }
    if (at->used >= r.scheduler.CurrentTick()) {
        async_why = "the graphics list uses what it writes";
        ++async_stats.held;
        return false;
    }
    wait = std::max(wait, at->used);
    async_job_side = std::max(async_job_side, r.scheduler.GetWorkSemaphore()->SideNeeded(at->used)); // PERF-SGT-496
    return true;
}

bool NativeRenderer::AsyncBlocksOk(VAddr address, u64 size, u64& wait) {
    if (Ctx().side.open && !RegionOver(address, size) && !ListedInPlace(address, size)) {
        async_why = "a region would be made while a list for the second queue is open"; // PERF-SGT-496: it may take one in
        ++async_stats.region;
        return false;
    }
    // PERF-GT7-399: by whole blocks. The particles' lists alternate between two fixed places but start a little
    // further along each frame: every one of them was new here.
    constexpr u64 Block = 256ull << 10;
    const bool exact = ExactUses();
    const VAddr first_byte = address, past_byte = address + size;
    size = Common::AlignUp(address + size, Block) - Common::AlignDown(address, Block);
    address = Common::AlignDown(address, Block);
    bool known = false;
    for (const auto& range : async_ranges) {
        if (address >= range.end || range.begin >= address + size) {
            continue;
        }
        known |= range.begin <= address && address + size <= range.end;
        if (exact) continue;
        if (r.scheduler.IsFree(range.used)) {
            continue;
        }
        if (range.used >= r.scheduler.CurrentTick()) {
            async_why = "the graphics list uses what it writes";
            ++async_stats.held;
            return false;
        }
#ifdef RYGT_VR_DEV
        if (static u32 shown = 0; shown++ % 700 < 14) {
            std::fprintf(stderr, "[ring] wait %llx +%llx used %llu now %llu done %llu frame %llu\n", (unsigned long long)address, (unsigned long long)size, (unsigned long long)range.used,
                         (unsigned long long)r.scheduler.CurrentTick(), (unsigned long long)r.scheduler.GetWorkSemaphore()->KnownGpuTick(), (unsigned long long)frame);
        }
#endif
        wait = std::max(wait, range.used);
        async_job_side = std::max(async_job_side, r.scheduler.GetWorkSemaphore()->SideNeeded(range.used)); // PERF-SGT-496
    }
    if (known && exact) { // PERF-GT7-854
        NoteUseFrame();
        for (const AsyncUse& use : async_uses) {
            if (use.begin >= past_byte || first_byte >= use.end) continue;
            const u64 tick = UsesByList() ? std::min(UseTick(use.frame), use.used) : UseTick(use.frame);
            if (r.scheduler.IsFree(tick)) continue;
#ifdef RYGT_VR_DEV
            if (RyVr::g_times_on.load(std::memory_order_relaxed)) { // DIAG-GT7-854
                std::fprintf(stderr, "[use] q%u writes %llx+%llx, drawn %llx+%llx frames ago %llu, tick %llu now %llu done %llu\n", AmdGpu::t_guest_queue, (unsigned long long)first_byte,
                             (unsigned long long)(past_byte - first_byte), (unsigned long long)use.begin, (unsigned long long)(use.end - use.begin), (unsigned long long)(frame - use.frame),
                             (unsigned long long)tick, (unsigned long long)r.scheduler.CurrentTick(), (unsigned long long)r.scheduler.GetWorkSemaphore()->KnownGpuTick());
            }
#endif
            if (tick >= r.scheduler.CurrentTick()) {
                async_why = "the graphics list uses what it writes";
                ++async_stats.held;
                return false;
            }
#ifdef RYGT_VR_DEV
            static const bool ceiling = [] { // DIAG-GT7-854: what these waits cost at most, by turns with RYGT_VR_AB=y; the pictures may be wrong
                const char* const env = std::getenv("RYGT_VR_AB");
                return env && std::strchr(env, 'y');
            }();
            if (ceiling && RytyVr::Ab::Side('y')) continue;
#endif
            wait = std::max(wait, tick);
            async_job_side = std::max(async_job_side, r.scheduler.GetWorkSemaphore()->SideNeeded(tick));
        }
#ifdef RYGT_VR_DEV
        if (UseCheckOn()) {
            static u64 asked = 0, missed = 0, since = frame;
            ++asked;
            for (const BoundUse& use : bound_uses) {
                if (use.begin >= past_byte || first_byte >= use.end || use.tick <= wait || r.scheduler.IsFree(use.tick)) continue;
                if (missed++ % 500 < 12) {
                    std::fprintf(stderr, "[usecheck] MISSED: q%u writes %llx+%llx, program %llx reads %llx+%llx in list %llu, waits for %llu, now %llu\n", AmdGpu::t_guest_queue,
                                 (unsigned long long)first_byte, (unsigned long long)(past_byte - first_byte), (unsigned long long)use.program, (unsigned long long)use.begin,
                                 (unsigned long long)(use.end - use.begin), (unsigned long long)use.tick, (unsigned long long)wait, (unsigned long long)r.scheduler.CurrentTick());
                }
            }
            if (frame >= since + 600) {
                std::fprintf(stderr, "[usecheck] %llu writes let through, %llu over a use nobody waited for; %zu uses held\n", (unsigned long long)asked, (unsigned long long)missed,
                             bound_uses.size());
                asked = missed = 0, since = frame;
            }
        }
#endif
    }
    if (known) {
        return true;
    }
    if (exact) NoteUse(first_byte, past_byte); // (by whom, nobody noted)
    AddAsyncRange(address, address + size, false);
#ifdef RYGT_VR_DEV
    if (static u32 shown = 0; shown++ % 600 < 30) {
        std::fprintf(stderr, "[ring] first %llx +%llx frame %llu known %zu\n", (unsigned long long)address, (unsigned long long)size, (unsigned long long)frame, async_ranges.size());
    }
#endif
    return false;
}

/// Whether the shader may sample this picture on the compute queue: binding it must record nothing (its
/// work would belong to the graphics list), and the graphics work that filled it must be submitted.
bool NativeRenderer::AsyncPictureOk(const Shader::ImageResource& image, const Shader::Info& cs,
                                    u64& wait) {
    async_why = "a picture it writes";
    if (image.is_written || image.is_atomic || image.mip_fallback_mode != Shader::MipStorageFallbackMode::None) {
        return false;
    }
    async_why = "a depth picture";
    if (image.is_depth) {
        return false;
    }
    async_why = "a kind of picture";
    const auto tsharp = image.GetSharp(cs);
#ifdef RYGT_VR_DEV
    if (static u32 shown = 0; cs.pgm_hash == 0xf0ea2249 && shown++ % 400 < 4) {
        const VideoCore::TextureCache::ImageDesc shown_desc{tsharp, image};
        auto* const at = tsharp.Address() ? registry->Find(shown_desc.info, false, frame, false) : nullptr;
        std::fprintf(stderr, "[ring] picture %llx %ux%ux%u type %u fmt %u/%u mips %u found %d made %d written %lld upload %lld frame %llu usage\n",
                     (unsigned long long)tsharp.Address(), tsharp.width + 1, tsharp.height + 1, tsharp.depth + 1, u32(tsharp.GetType()),
                     u32(tsharp.GetDataFmt()), u32(tsharp.GetNumberFmt()), u32(tsharp.last_level), at != nullptr,
                     at && at->image, at ? (long long)at->written_frame.load() : -1, at ? (long long)at->upload_frame.load() : -1,
                     (unsigned long long)frame);
    }
#endif
    if (tsharp.Address() == 0 || tsharp.width + 1 > ::Native::cascade_side || tsharp.height + 1 > ::Native::cascade_side ||
        !r.memory->IsValidGpuMapping(tsharp.Address(), 0) ||
        VideoCore::CheckImageDescriptorGeometry(tsharp, r.instance.GetImageLimits()) !=
            VideoCore::ImageDescriptorGeometryError::None ||
        LiverpoolToVK::TrySurfaceFormat(tsharp.GetDataFmt(), tsharp.GetNumberFmt()) ==
            vk::Format::eUndefined) {
        return false;
    }
    const VideoCore::TextureCache::ImageDesc desc{tsharp, image};
    auto* const entry = registry->Find(desc.info, false, frame, false);
    if (!entry || !entry->image) {
        async_why = "a picture not made yet";
        return false;
    }
    const auto& made = entry->image->Desc();
    async_why = "a large picture";
    const bool four_maps = ::Native::IsSunMap(made.width, made.height, made.layers, made.mips);
    if (made.samples > 1 || ((made.width > 256 || made.height > 256) && !four_maps)) {
        // PERF-SGT-499: once for each, so that a log tells which picture keeps a job, and what waits for it, with the graphics.
        static std::vector<std::pair<u64, VAddr>> said;
        if (const std::pair<u64, VAddr> one{cs.pgm_hash, tsharp.Address()};
            said.size() < 16 && std::ranges::find(said, one) == said.end()) {
            said.push_back(one);
            LOG_WARNING(Render_Vulkan, "PERF-SGT-499: program {:#x} stays with the graphics for a picture of {}x{}, {} layers, {} mips",
                        cs.pgm_hash, made.width, made.height, made.layers, made.mips);
        }
        return false; // not shared between the queues
    }
    async_why = "a picture with work to do";
    if (entry->rewrite != Native::ImageEntry::Rewrite::None || entry->stencil_clear_pending ||
        entry->sources_dirty.load(std::memory_order_acquire) ||
        entry->needs_upload.load(std::memory_order_acquire) ||
        entry->force_upload.load(std::memory_order_acquire) || entry->info.resources.layers >= 16 ||
        (entry->from_cpu ? entry->gpu_rewritten.load(std::memory_order_relaxed) > entry->rewrite_seen
                         : entry->possible_depth_twin.load(std::memory_order_acquire))) {
        return false;
    }
    const u64 uploaded = entry->upload_frame.load(std::memory_order_relaxed);
    const u64 brought = std::max(entry->made_frame, uploaded == UINT64_MAX ? u64{0} : uploaded);
    const u64 written = entry->written_frame.load(std::memory_order_relaxed);
    // PERF-SGT-499: the list that last drew into it is with the card already. So behind that one, and not behind the rest of
    // its frame: GT7's particles read the sun's shadow maps, drawn at a frame's start, and the game cannot finish the next
    // frame before they answer.
    if (const u64 tick = entry->written_tick.load(std::memory_order_relaxed);
        written > brought && tick != 0 && tick < r.scheduler.CurrentTick()) {
        wait = std::max(wait, tick);
        return true;
    }
    const u64 filled = std::max(brought, written);
    async_why = "a picture filled in this frame";
    for (const auto& [at, tick] : {async_frames[1], async_frames[0]}) { // the older one first
        if (filled < at && tick < r.scheduler.CurrentTick()) {
            wait = std::max(wait, tick); // also makes its contents visible to the other queue
            return true;
        }
    }
    return false;
}

bool NativeRenderer::AsyncShaderOk(const Shader::Info& cs, u64& wait) {
    if (cs.uses_dma) {
        async_why = "memory read through pointers";
        ++async_stats.pictures;
        return false;
    }
    for (const auto& image : cs.images) {
        if (!AsyncPictureOk(image, cs, wait)) {
            ++async_stats.pictures;
            return false;
        }
    }
    for (const auto& buffer : cs.buffers) {
        // Uploaded for this dispatch, or scratch memory this queue has its own buffer for.
        if (buffer.buffer_type == Shader::BufferType::Flatbuf ||
            buffer.buffer_type == Shader::BufferType::DirectTable ||
            buffer.buffer_type == Shader::BufferType::SharedMemory) {
            continue;
        }
        if (buffer.buffer_type == Shader::BufferType::GdsBuffer && AmdGpu::t_guest_queue == AsyncCompute::GridLane) {
            if (!AsyncCountersOk(wait)) { // PERF-SGT-500
                return false;
            }
            continue;
        }
        if (buffer.IsSpecial()) {
            async_why = buffer.buffer_type == Shader::BufferType::GdsBuffer ? "the global counters"
                                                                           : "another special buffer";
            ++async_stats.pictures;
            return false;
        }
        const auto sharp = buffer.GetSharp(cs);
        if (sharp.base_address == 0 || sharp.GetSize() == 0) {
            continue;
        }
        // PERF-GT7-399: a pointer it only reads through has no end ("to the end of memory"): what lies at its start.
        const u64 reach = !buffer.is_written && sharp.GetSize() > (64ull << 20) ? 64ull << 10 : sharp.GetSize();
        if (!AsyncRangeOk(sharp.base_address, reach, wait) ||
            (buffer.is_written && !AsyncWriteOk(sharp.base_address, sharp.GetSize(), wait))) {
            return false;
        }
    }
    return true;
}

bool NativeRenderer::AsyncCountersOk(u64& wait) {
    const u64 used = gds_ticks[0];
    if (used >= r.scheduler.CurrentTick()) {
        async_why = "the graphics list uses the global counters";
        ++async_stats.held;
        return false;
    }
    wait = std::max(wait, used);
    return true;
}

bool NativeRenderer::AsyncCopyOk(const AsyncCopy& copy, u64& wait) {
    if ((copy.dst_gds || copy.src_gds) && !AsyncCountersOk(wait)) {
        return false;
    }
    if (!copy.src_gds && !AsyncRangeOk(copy.src, copy.size, wait)) {
        return false;
    }
    return copy.dst_gds || (AsyncRangeOk(copy.dst, copy.size, wait) && AsyncWriteOk(copy.dst, copy.size, wait));
}

NativeRenderer::AsyncScope::AsyncScope(NativeRenderer& native_, const Shader::Info* cs,
                                       VAddr address, u64 size, const AsyncCopy* copy)
    : native{native_} {
    if (!native.async || native.in_async) {
        return;
    }
    if (const u32 now = AmdGpu::t_guest_queue; cs && cs->pgm_hash == kRingProgram && AsyncQueues() == 0 &&
                                               now < 32 && now != g_ring.load(std::memory_order_relaxed)) {
        LOG_WARNING(Render_Vulkan, "PERF-GT7-318: the particles' ring is guest queue {}", now);
        g_ring.store(now, std::memory_order_relaxed);
        // What it left with the graphics was not noted so far: this time it goes there too.
        native.async_after[now] = native.r.scheduler.CurrentTick();
        AsyncCompute::guest_queues.store(1u << now | 1u << g_second_ring.load(), std::memory_order_relaxed);
    }
    if (const u32 now = AmdGpu::t_guest_queue; cs && cs->pgm_hash == kSecondProgram && AsyncQueues() == 0 &&
                                               SecondRing() && now != 0 && now < 32 &&
                                               now != g_second_ring.load(std::memory_order_relaxed)) {
        LOG_WARNING(Render_Vulkan, "PERF-GT7-399: the second ring is guest queue {}", now);
        g_second_ring.store(now, std::memory_order_relaxed);
        native.async_after[now] = native.r.scheduler.CurrentTick();
        AsyncCompute::guest_queues.store(1u << now | 1u << g_ring.load(), std::memory_order_relaxed);
    }
    if (const u32 now = AmdGpu::t_guest_queue; cs && cs->pgm_hash == kCullProgram && AsyncQueues() == 0 && CullQueue() &&
                                               now != 0 && now < 32 && now != AsyncCompute::cull_queue.load(std::memory_order_relaxed)) {
        LOG_WARNING(Render_Vulkan, "PERF-GT7-756: the culling is guest queue {}", now);
        AsyncCompute::cull_queue.store(now, std::memory_order_relaxed);
        native.async_after[now] = native.r.scheduler.CurrentTick();
    }
    if (const u32 now = AmdGpu::t_guest_queue; cs && cs->pgm_hash == kGridProgram && now != 0 && now < AsyncCompute::GridLane &&
                                               now != AsyncCompute::grid_ring.load(std::memory_order_relaxed)) {
        LOG_WARNING(Render_Vulkan, "PERF-SGT-500: the depth grid is guest queue {}", now);
        AsyncCompute::grid_ring.store(now, std::memory_order_relaxed);
    }
    if (cs) RYVR_TIME('p', u64(AmdGpu::t_guest_queue) << 48 | (cs->pgm_hash & 0xffffffff));
    for (size_t i = 0; cs && i < AsyncCompute::RainPrograms.size(); ++i) { // PERF-GT7-723
        if (auto& at = AsyncCompute::rain_programs[i];
            cs->pgm_hash == AsyncCompute::RainPrograms[i] && at.load(std::memory_order_relaxed) != cs->pgm_base) {
            LOG_WARNING(Render_Vulkan, "PERF-GT7-723: the rain's program {:#x} is at {:#x}, guest queue {}", cs->pgm_hash,
                        cs->pgm_base, AmdGpu::t_guest_queue);
            at.store(cs->pgm_base, std::memory_order_relaxed);
        }
    }
    queue = CurrentAsyncQueue();
#ifdef RYGT_VR_DEV
    // DIAG-GT7-780: RYGT_TEST_STRESS=1 and RYGT_VR_AB=x, m or g: what happens now and then done on purpose, on the new side only.
    bool stress = false;
    static const bool stress_asked = std::getenv("RYGT_TEST_STRESS") != nullptr; // (m and g also compare other things)
    if (stress_asked && RytyVr::Ab::g_on && cs && cs->pgm_hash == kCullProgram && RytyVr::Ab::Side(RytyVr::Ab::g_what) &&
        (RytyVr::Ab::g_what == 'x' || RytyVr::Ab::g_what == 'm' || RytyVr::Ab::g_what == 'g')) {
        static u32 turn = 0, done = 0;
        if (++turn % 60 == 0) {
            if (RytyVr::Ab::g_what == 'x') {
                stress = true, ++done;
            } else if (RytyVr::Ab::g_what == 'm' && !native.mirrors.empty()) {
                const Mirror& mirror = *native.mirror_ptrs[(turn / 60 * 7) % native.mirror_ptrs.size()];
                native.DropMirrors(mirror.begin, mirror.end - mirror.begin), ++done;
            } else if (RytyVr::Ab::g_what == 'g') {
                std::vector<const Shader::BufferResource*> written;
                for (const auto& buffer : cs->buffers) {
                    if (buffer.is_written && !buffer.IsSpecial()) written.push_back(&buffer);
                }
                if (!written.empty()) {
                    const auto sharp = written[(turn / 60) % written.size()]->GetSharp(*cs);
                    const Region* const region = sharp.base_address ? native.RegionOver(sharp.base_address, sharp.GetSize()) : nullptr;
                    if (region && native.MakeRegion(region->begin, region->end - region->begin, true)) ++done;
                }
            }
            RytyVr::Events::Note("on purpose", turn);
            if (done % 200 == 1) std::fprintf(stderr, "[stress] %c: %u of %u rounds\n", RytyVr::Ab::g_what.load(), done, turn);
        }
    }
    if (stress) return;
#endif
    if (queue == 0 || !AsyncOn() || QueueRests(queue)) {
        return;
    }
    if (queue == AsyncCompute::GridLane) {
        // What the ring had on the second queue before this lane took it over. A list still open there goes out now: a lane
        // never waits for one (see vk_rasterizer_native_second_queue.cpp).
        if (native.Ctx().side.open) {
            native.SendSide();
        }
        native.async_side_after[queue] = std::max(native.async_side_after[queue], native.SideOf(AmdGpu::t_guest_dispatch.queue));
    }
    // What this queue did or waits for among the graphics work: submitted, the list waits for it on
    // the GPU; still being recorded, this goes after it there.
    auto& scheduler = native.r.scheduler;
    if (native.async_frames[0].first != native.frame) {
        native.async_frames[1] = native.async_frames[0];
        native.async_frames[0] = {native.frame, scheduler.CurrentTick()};
    }
    // Once for each shader and reason, so a log tells which ring this is and what holds it back.
    const auto told = [&](const char* how) {
#ifdef RYGT_VR_DEV
        static std::map<std::pair<u64, std::string>, u32> counts; // DIAG-GT7-398
        static u32 total = 0;
        ++counts[{cs ? cs->pgm_hash : 0, how}];
        if (++total == 6000) {
            for (const auto& [key, n] : counts) {
                std::fprintf(stderr, "[ring] %llx %s: %u\n", (unsigned long long)key.first, key.second.c_str(), n);
            }
            std::fprintf(stderr, "[ring] --\n");
            counts.clear();
            total = 0;
        }
#endif
        static std::vector<std::pair<u64, const char*>> said;
        const std::pair<u64, const char*> line{cs ? cs->pgm_hash : 0, how};
        if (said.size() < 128 && std::ranges::find(said, line) == said.end()) {
            said.push_back(line);
            LOG_WARNING(Render_Vulkan, "PERF-GT7-318: queue {} program {:#x}: {}", queue, line.first, how);
        }
    };
    const u64 after = native.async_after[queue];
    const bool pending = after != 0 && !scheduler.IsOwnDone(after); // (this queue has no work on the second one, PERF-SGT-496)
    native.async_job_side = native.async_side_after[queue];
    if (pending && after >= scheduler.CurrentTick()) {
        ++native.async_stats.after;
        told("with the graphics: after its own work there");
        return;
    }
    u64 wait = pending ? after : 0;
    const bool fits = copy ? native.AsyncCopyOk(*copy, wait)
                           : (!cs || native.AsyncShaderOk(*cs, wait)) && native.AsyncRangeOk(address, size, wait) &&
                                 (cs || native.AsyncWriteOk(address, size, wait));
    if (!fits) {
        told(native.async_why);
        return;
    }
    told(scheduler.IsOwnDone(wait) ? "compute queue" : "compute queue, behind graphics work");
    native.async_wait = std::max(native.async_wait, wait);
    native.async_side_wait = std::max(native.async_side_wait, native.async_job_side);
    ++native.async_stats.taken;
    native.SwapAsync(true);
    entered = true;
}

NativeRenderer::AsyncScope::~AsyncScope() {
    if (entered) {
        native.SwapAsync(false);
    } else if (const u32 of = queue != 0 ? queue : GridRing(); of != 0) {
        const u64 tick = native.r.scheduler.CurrentTick();
        native.async_after[of] = native.Ctx().stream.list ? tick : tick - 1;
    }
}

void NativeRenderer::SwapAsync(bool to_async) {
    RecordContext& c = Ctx();
    std::swap(c.stream_now, c.stream_aside); // PERF-GT7-835
    std::swap(c.snapshot_upload_memo, c.async_snapshot_memo);
    in_async = to_async;
    RytyVr::Early::g_compute_list = to_async; // FIX-GT7-779
    GpuMarkers::t_async = to_async;
}

int NativeRenderer::RepeatedJobs() {
    static const int mode = [] {
        const char* env = std::getenv("SHADGT_REPEAT_JOBS");
        return env && env[0] == '0' ? 0 : env && env[0] == 'c' ? 2 : 1;
    }();
    return mode;
}

bool NativeRenderer::RepeatsDirectRows() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_REPEAT_JOBS_DIRECT");
        return !(env && env[0] == '0');
    }();
    return on;
}

/// What the look-ups of a job of the compute list and its way there (AsyncScope) go by.
NativeRenderer::RepeatedJob::Stamps NativeRenderer::JobStamps(const Stream& s) const {
    const u32 queue = std::min<u32>(AmdGpu::t_guest_queue, 31);
    return {frame,
            s.serial,
            s.resource_recording_serial,
            regions_taken_in,
            region_writes_sorted,
            registry->Generation(),
            samplers_dropped.load(std::memory_order_acquire),
            AreaStamp(true),
            PerFrameEnd(),
            VideoCore::g_upload_epoch.load(std::memory_order_acquire),
            r.scheduler.CurrentTick(),
            u64(frame_writebacks.size()) << 32 | writebacks.size(),
            async_after[queue],
            async_side_after[queue],
            gpu_write_notes.load(std::memory_order_acquire), // these two the job itself moves (NoteJob)
            reinterpret_cast<u64>(s.open_writeback.get())};
}

#ifdef RYGT_VR_DEV
#define JOB_END(why) (NoteJobEnd(why, __LINE__), false)
static void NoteJobEnd(bool done, int line) {
    static std::map<int, u32> ends;
    static u32 total = 0;
    ++ends[done ? 0 : line];
    if (++total < 100000) return;
    std::string text;
    for (const auto& [at, n] : ends) text += at == 0 ? fmt::format(" repeated {}", n) : fmt::format(", {}: {}", at, n);
    std::fprintf(stderr, "[again]%s\n", text.c_str());
    ends.clear();
    total = 0;
}
#define NOT_NOTED(why) NoteJobEnd(false, why)
#else
#define JOB_END(why) false
#define NOT_NOTED(why) ((void)0)
#endif

bool NativeRenderer::RepeatTable(const Shader::Info& cs, DrawBindings& b, u64& wait) {
    const RepeatedJob& last = repeated_job;
    if (b.noted_job != last.job || !b.TablesOnly() || b.failed || b.buffers.size() != cs.buffers.size() ||
        b.buffer_places.size() != cs.buffers.size()) {
        return false;
    }
    const u32 set = Shader::Backend::StageSet(u32(cs.sw_stage));
    const auto start = PlanStageResourceBindings(cs, Shader::Backend::StageStart(u32(cs.sw_stage)), false).buffers;
    if (!repeated_part) repeated_part = std::make_unique<DrawBindings>();
    DrawBindings& part = *repeated_part;
    for (u32 i = 0; i < cs.buffers.size(); ++i) {
        const auto& desc = cs.buffers[i];
        if (!desc.IsSpecial()) {
            std::array<u32, 4> now{}, before{};
            desc.sharp_fetch.Fetch(cs.flattened_ud_buf.data(), reinterpret_cast<AmdGpu::Buffer*>(now.data()));
            desc.sharp_fetch.Fetch(last.flat.data(), reinterpret_cast<AmdGpu::Buffer*>(before.data()));
            if (now == before) {
                continue;
            }
            if (last.rows >> std::min<u32>(i, 63) & 1) return false; // the direct table holds the old one
            const auto sharp = desc.GetSharp(cs);
            if (desc.is_written || !sharp.base_address || !sharp.GetSize()) return false;
            const u64 reach = sharp.GetSize() > (64ull << 20) ? 64ull << 10 : sharp.GetSize(); // as AsyncShaderOk
            if (!AsyncRangeOk(sharp.base_address, reach, wait)) return false;
        } else if (desc.buffer_type == Shader::BufferType::DirectTable) { // no row in it, or only of buffers that stay (NoteJob)
            continue;
        }
        // As BeginTables leaves it for this buffer: at the same place in a table of the same size.
        const u32 row = 8 + i * 4;
        part.Clear();
        part.direct_tables = true;
        part.table_sets = b.table_sets;
        part.heap = b.heap;
        part.slot_sequence = b.slot_sequence;
        part.push = b.push;
        part.tables[set].assign(b.tables[set].size(), 0u);
        part.table_next[set] = row;
        auto binding = start;
        binding.unified += i;
        binding.buffer += i;
        BindBuffers(cs, r.liverpool->DrawRegs(), true, binding, part, i, i + 1);
        if (part.failed || part.writes_buffers || !part.gpu_writes.empty() || part.region_writeback || part.buffers.size() != 1 ||
            part.buffer_places.size() != 1) {
            return false;
        }
        b.push = part.push; // (its offset in it)
        b.buffers[i] = part.buffers[0];
        b.buffer_places[i] = part.buffer_places[0];
        std::copy_n(part.tables[set].begin() + row, 4, b.tables[set].begin() + row);
    }
    return true;
}

bool NativeRenderer::RepeatJob(const ComputePipeline& pipeline, u32 x, u32 y, u32 z) {
    RepeatedJob& last = repeated_job;
    last.check.waiting = false;
    // Whatever comes now, only this one's own notes may be repeated after it.
    if (!last.pipeline) return JOB_END(false);
    if (std::exchange(last.pipeline, nullptr) != &pipeline) return JOB_END(false);
    RecordContext& c = Ctx();
    const auto& guest = AmdGpu::t_guest_dispatch;
    const Shader::Info& cs = pipeline.GetStage(Shader::SwStage::Compute);
    {
        const Stream& s = c.async_stream;
        if (last.job + 1 != AmdGpu::t_recorder_jobs || last.queue != AmdGpu::t_guest_queue || in_async || !s.list || bool(binder) == Common::BindlessOn() ||
            !AsyncOn() || QueueRests(last.queue)) {
            return JOB_END(false);
        }
        // As RunNeedsBarrier has it: no barrier between two jobs the game does not order.
        if (!guest.unsynced || guest.queue == ~0u || guest.queue != s.run_queue || s.run_program != cs.pgm_hash ||
            s.run_commands != s.commands || s.run_serial != s.resource_recording_serial || !writebacks.empty() ||
            s.buffers_written.foreign || !s.attach_dirty.entries.empty()) {
            return JOB_END(false);
        }
        if (last.flat.size() != cs.flattened_ud_buf.size() || last.stamps != JobStamps(s) || per_frame_drop_due ||
            has_pending_region_writes.load(std::memory_order_acquire) || device->PendingImageInit() || registry->HasPendingUploads() ||
            r.FrameDumpActive() || GpuMarkers::On() || Native::GpuCheckpoints::Requested() ||
            (s.open_writeback && !RegionPlanValid(*s.open_writeback))) {
            return JOB_END(false);
        }
    }
    struct Swapped {
        NativeRenderer& renderer;
        explicit Swapped(NativeRenderer& renderer_) : renderer{renderer_} {
            renderer.SwapAsync(true);
        }
        ~Swapped() {
            renderer.SwapAsync(false);
        }
        Swapped(const Swapped&) = delete;
        Swapped& operator=(const Swapped&) = delete;
    } swapped{*this};
    Stream& s = c.stream;
    const u32 commands = s.commands;
    const bool bindless = Common::BindlessOn(); // PERF-SGT-503: NextBindings is the one of the job before
    const DrawBindings& was = *last.bindings;
    DrawBindings& b = NextBindings();
    if (bindless && &b != &was) return JOB_END(false);
    if (!bindless) {
        b.Clear();
        b.push = was.push;
    }
    auto binding = PlanStageResourceBindings(cs, Shader::Backend::StageStart(u32(cs.sw_stage)), false).buffers;
    const u8 set = u8(Shader::Backend::StageSet(u32(cs.sw_stage)));
    u64 wait = 0;
    async_job_side = async_side_after[last.queue];
    const u32 rows_before = direct_rows;
    const auto take = [&](u32 i) {
        b.buffers.push_back(was.buffers[i]);
        b.AppendStorageWrite(binding.unified++, true);
        b.write_sets.push_back(set);
        ++binding.buffer;
    };
    if (bindless && !RepeatTable(cs, b, wait)) return JOB_END(false);
    for (u32 i = 0; !bindless && i < cs.buffers.size(); ++i) {
        const auto& desc = cs.buffers[i];
        if (!desc.IsSpecial()) {
            std::array<u32, 4> now{}, before{};
            desc.sharp_fetch.Fetch(cs.flattened_ud_buf.data(), reinterpret_cast<AmdGpu::Buffer*>(now.data()));
            desc.sharp_fetch.Fetch(last.flat.data(), reinterpret_cast<AmdGpu::Buffer*>(before.data()));
            if (now == before) {
                take(i);
                continue;
            }
            if (last.rows >> std::min<u32>(i, 63) & 1) return JOB_END(false); // the table taken over holds the old one
            const auto sharp = desc.GetSharp(cs);
            if (desc.is_written || !sharp.base_address || !sharp.GetSize()) return JOB_END(false);
            const u64 reach = sharp.GetSize() > (64ull << 20) ? 64ull << 10 : sharp.GetSize(); // as AsyncShaderOk
            if (!AsyncRangeOk(sharp.base_address, reach, wait)) return JOB_END(false);
        } else if (desc.buffer_type == Shader::BufferType::DirectTable) { // no row in it, or only of buffers that stay (NoteJob)
            take(i);
            continue;
        }
        BindBuffers(cs, r.liverpool->DrawRegs(), true, binding, b, i, i + 1);
    }
    // One of them may have been brought up to date first, a region grown: the full way sees to what follows from that.
    if ((!bindless && (b.failed || b.writes_buffers || !b.gpu_writes.empty() || b.region_writeback || b.buffers.size() != was.buffers.size())) ||
        direct_rows != rows_before || s.commands != commands || last.stamps != JobStamps(s)) {
        return JOB_END(false);
    }
    if (RepeatedJobs() == 2) {
        last.check.waiting = true;
        last.check.stamps = last.stamps;
        last.check.wait = std::max(async_wait, wait);
        last.check.push = b.push;
        last.check.buffers.assign(b.buffers.begin(), b.buffers.end());
        if (bindless) last.check.table = b.tables[set];
        return JOB_END(true);
    }
    RYVR_TIME('p', u64(AmdGpu::t_guest_queue) << 48 | (cs.pgm_hash & 0xffffffff));
    async_wait = std::max(async_wait, wait);
    async_side_wait = std::max(async_side_wait, async_job_side);
    ++async_stats.taken;
    struct RingHold { // PERF-GT7-834
        CommandRing* ring;
        explicit RingHold(CommandRing* ring_) : ring{ring_} {
            if (ring) ring->Hold();
        }
        ~RingHold() {
            if (ring) ring->Release();
        }
        RingHold(const RingHold&) = delete;
        RingHold& operator=(const RingHold&) = delete;
    } ring_hold{PerFrameShadow::lane ? nullptr : r.scheduler.CommandThreadRing()};
    const CmdBuf cmdbuf{s.cmd};
    s.pipelines.Compute(pipeline.Handle(), r.instance.IsIntel(), [&] {
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline.Handle());
    });
    PushBindings(pipeline, vk::PipelineBindPoint::eCompute, b);
    if (!b.failed) cmdbuf.dispatch(x, y, z); // (as in full: no memory for its table)
    s.buffers_written = true; // what it wrote is noted since the job before, which wrote the same
    s.buffers_written.foreign = false;
    NATIVE_DIAGNOSTIC(++stats.dispatches);
    s.run_commands = ++s.commands;
    last.pipeline = &pipeline;
    last.bindings = &b;
    last.job = AmdGpu::t_recorder_jobs;
    b.noted_job = b.failed ? 0 : last.job;
    last.flat.assign(cs.flattened_ud_buf.begin(), cs.flattened_ud_buf.end());
    (void)JOB_END(true);
#ifdef RYGT_VR_DEV
    AmdGpu::g_job_width = 1, AmdGpu::g_job_height = 0; // told apart from those recorded in full
    if (s.gpu_timing) GpuTimeMark(s, __LINE__); // DIAG-GT7-819
#endif
    return true;
}

void NativeRenderer::NoteJob(const ComputePipeline& pipeline, const DrawBindings& b, const RepeatedJob::Stamps& before, u32 rows_before) {
    RepeatedJob& last = repeated_job;
    const Shader::Info& cs = pipeline.GetStage(Shader::SwStage::Compute);
    const Stream& s = Ctx().stream;
    const u64 rows = direct_rows != rows_before ? direct_row_bits : 0;
    if (b.failed || b.region_writeback || b.fill_pattern || b.buffers.size() != cs.buffers.size() || !cs.images.empty() ||
        !cs.samplers.empty() || cs.uses_dma || (rows != 0 && (!RepeatsDirectRows() || rows >> 63)) || (Common::BindlessOn() && !b.TablesOnly()) || GridVramMode() != 0) {
        NOT_NOTED(2000 + b.failed + 2 * bool(b.region_writeback) + 4 * bool(b.fill_pattern) + 8 * !cs.images.empty() + 16 * !cs.samplers.empty() +
                  32 * cs.uses_dma + 64 * (direct_rows != rows_before));
        return;
    }
    const auto after = JobStamps(s);
    // Its own notes aside: the last two.
    if (const auto other = std::mismatch(before.begin(), before.end() - 2, after.begin()); other.first != before.end() - 2) {
        NOT_NOTED(3000 + int(other.first - before.begin()));
        return;
    }
    for (u32 i = 0; i < cs.buffers.size(); ++i) {
        const auto& desc = cs.buffers[i];
        if (desc.IsSpecial()) {
            if (desc.buffer_type != Shader::BufferType::Flatbuf && desc.buffer_type != Shader::BufferType::SharedMemory &&
                desc.buffer_type != Shader::BufferType::DirectTable) {
                NOT_NOTED(4000 + int(desc.buffer_type));
                return;
            }
            continue;
        }
        const auto sharp = desc.GetSharp(cs);
        if (!sharp.base_address || !sharp.GetSize()) continue; // bound empty, and again as long as it says so
        const bool row = rows >> std::min<u32>(i, 63) & 1; // read in guest memory: it has no descriptor
        if (row && desc.is_written) { // each write there is noted
            NOT_NOTED(7000 + int(i));
            return;
        }
        if (!b.buffers[i].buffer && !row) {
            NOT_NOTED(5000 + int(i));
            return;
        }
        if (desc.is_written) continue;
        // PERF-GT7-843: a large list copied for this job alone (its mirror was not ready) may have its mirror by the next one. The
        // copy held the same, but no stamp tells of the change: 2 of 2.3 million repeats differed from the full way like that.
        // PERF-SGT-503: or gathered on the card for this list: 3 of 323,525 repeats with bindless.
        if (!row && b.buffers[i].range >= 64_KB &&
            (std::ranges::any_of(s.chunks, [&](const auto& chunk) {
                 return vk::Buffer{Handle<VkBuffer_T>(chunk.buffer->NativeHandle())} == b.buffers[i].buffer;
             }) ||
             std::ranges::any_of(s.gathers, [&](const auto& gather) { return vk::Buffer{gather.second} == b.buffers[i].buffer; }))) {
            NOT_NOTED(8000 + int(i));
            return;
        }
        // One it reads where it writes would be looked up anew: what lies there is the card's now.
        const u64 reach = std::min<u64>(sharp.GetSize(), b.buffers[i].range);
        for (const auto& [address, size] : b.gpu_writes) {
            if (sharp.base_address < address + size && address < sharp.base_address + reach) {
                NOT_NOTED(6000 + int(i));
                return;
            }
        }
    }
    last.pipeline = &pipeline;
    last.bindings = &b;
    last.job = AmdGpu::t_recorder_jobs;
    b.noted_job = last.job;
    last.queue = AmdGpu::t_guest_queue;
    last.stamps = after;
    last.rows = rows;
    last.flat.assign(cs.flattened_ud_buf.begin(), cs.flattened_ud_buf.end());
}

void NativeRenderer::CheckRepeatedJob(const DrawBindings& b, bool barrier) {
    auto& check = repeated_job.check;
    check.waiting = false;
    static u64 checked = 0, wrong = 0, moved = 0;
    // What another thread changed since the repeat would have been recorded: the full way took the newer state, a repeat of
    // that moment the one that held. No fault. (The last two the job itself moves.)
    const auto now = JobStamps(Ctx().stream);
    const auto other = std::mismatch(check.stamps.begin(), check.stamps.end() - 2, now.begin());
    const auto uploaded = [&](vk::Buffer buffer) {
        return std::ranges::any_of(Ctx().stream.chunks, [&](const auto& chunk) {
            return vk::Buffer{Handle<VkBuffer_T>(chunk.buffer->NativeHandle())} == buffer;
        });
    };
    int at = -1;
    if (barrier || !in_async || b.region_writeback || check.wait != async_wait) {
        at = barrier ? 1000 : !in_async ? 1001 : b.region_writeback ? 1002 : 1003;
    } else {
        auto repeated = check.push, full = b.push;
        for (u32 set = 0; Common::BindlessOn() && set < Shader::Backend::MaxDescriptorSets; ++set) { // where its table went
            if (b.table_sets & (1u << set)) repeated.SetBindlessTable(set, 0), full.SetBindlessTable(set, 0);
        }
        if (check.buffers.size() != b.buffers.size() || std::memcmp(&repeated, &full, sizeof(full)) != 0) at = 1004;
    }
    for (size_t i = 0; at < 0 && i < b.buffers.size(); ++i) {
        const auto &x = check.buffers[i], &y = b.buffers[i];
        const bool copied = uploaded(x.buffer) && uploaded(y.buffer);
        if (copied ? x.range != y.range : x != y) at = int(i);
        if (Common::BindlessOn() && at < 0) { // PERF-SGT-503: its row in the table (a copy lies somewhere else each time)
            const auto& table = b.tables[Shader::Backend::StageSet(u32(Shader::SwStage::Compute))];
            const size_t row = 8 + i * 4, from = copied ? 2 : 0;
            if (row + 4 > table.size() || check.table.size() != table.size() ||
                !std::equal(table.begin() + row + from, table.begin() + row + 4, check.table.begin() + row + from)) {
                at = 1100 + int(i);
            }
        }
    }
    ++checked;
    if (at >= 0 && other.first != check.stamps.end() - 2) {
        ++moved;
        std::fprintf(stderr, "[vr] job repeat check: differs at %d, but stamp %d moved meanwhile (%llu)\n", at,
                     int(other.first - check.stamps.begin()), (unsigned long long)moved);
        at = -1;
    }
    if (at >= 0 && at < 1000) {
        const auto &x = check.buffers[at], &y = b.buffers[at];
        std::fprintf(stderr, "[vr] job repeat check: %p +%llx %llx%s, in full %p +%llx %llx%s\n", (void*)VkBuffer(x.buffer), (unsigned long long)x.offset,
                     (unsigned long long)x.range, uploaded(x.buffer) ? " copied" : "", (void*)VkBuffer(y.buffer), (unsigned long long)y.offset,
                     (unsigned long long)y.range, uploaded(y.buffer) ? " copied" : "");
    }
    if (at >= 0 && wrong++ < 40) {
        std::fprintf(stderr, "[vr] job repeat check: differs at %d of %zu buffers (%llu of %llu)\n", at, b.buffers.size(),
                     (unsigned long long)wrong, (unsigned long long)checked);
    }
    if (checked % 100000 == 0) {
        std::fprintf(stderr, "[vr] job repeat check: %llu checked, %llu wrong\n", (unsigned long long)checked, (unsigned long long)wrong);
    }
}

std::optional<std::pair<vk::Buffer, u64>> NativeRenderer::LendCounters(VAddr base, const LentCounters::Job& job) {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_VR_LEND_COUNTERS");
        return !(env && env[0] == '0');
    }();
    LentCounters& c = lent_counters;
    c.lent = false;
    auto* const direct = r.buffer_cache.GetDirectMemory();
    if (!on || !in_async || !RytyVr::Ab::Side('a') || !direct || RegionOver(base, job.size) || !direct->EnsureImported(base, job.size)) {
        return std::nullopt;
    }
    const auto view = direct->FindBuffer(base, job.size);
    if (!view) return std::nullopt;
    if (!c.buffer) {
        c.buffer = device->CreateBuffer({.size = 256 * c.Slots,
                                         .usage = Native::Rhi::BufferUsageStorage | Native::Rhi::BufferUsageTransferDst |
                                                  Native::Rhi::BufferUsageTransferSrc,
                                         .memory = Native::Rhi::MemoryKind::DeviceLocal,
                                         .name = "GT7 particle counters"});
        if (!c.buffer) return std::nullopt;
        std::fprintf(stderr, "[vr] the particles are counted in the card's memory\n");
    }
    c.guest = view->first->Handle();
    c.guest_offset = view->second;
    c.offset = u64{256} * (c.next++ % c.Slots);
    c.job = &job;
    c.lent = true;
    return std::pair{vk::Buffer{Handle<VkBuffer_T>(c.buffer->NativeHandle())}, c.offset};
}

/// Behind the barrier before the job, and ahead of the next one's.
void NativeRenderer::FetchCounters(Stream& s) {
    const LentCounters& c = lent_counters;
    s.cmd.copyBuffer(c.guest, vk::Buffer{Handle<VkBuffer_T>(c.buffer->NativeHandle())},
                     vk::BufferCopy{.srcOffset = c.guest_offset, .dstOffset = c.offset, .size = c.job->size});
    s.list->Barrier(Native::Rhi::ScopeTransfer, Native::Rhi::ScopeCompute);
}

void NativeRenderer::ReturnCounters(Stream& s) {
    LentCounters& c = lent_counters;
    s.list->Barrier(Native::Rhi::ScopeCompute, Native::Rhi::ScopeTransfer);
    s.cmd.copyBuffer(vk::Buffer{Handle<VkBuffer_T>(c.buffer->NativeHandle())}, c.guest,
                     vk::BufferCopy{.srcOffset = c.offset + c.job->counted, .dstOffset = c.guest_offset + c.job->counted, .size = c.job->counted_size});
    s.list->Barrier(Native::Rhi::ScopeAll, Native::Rhi::ScopeAll); // whoever comes next reads them in guest memory
    c.lent = false;
}

NativeRenderer::Stream& NativeRenderer::BeginAsync() {
    Stream& s = Ctx().stream;
    if (s.list) {
        return s;
    }
    CommandRing* const ring = PerFrameShadow::lane ? PerFrameShadow::lane : r.scheduler.CommandThreadRing();
    s.list = device->AcquireDeferredCommandList(ring, true);
    ASSERT_MSG(s.list, "no command list for the compute queue");
    s.list->Begin();
    s.cmd = CmdBuf{ring, reinterpret_cast<const vk::CommandBuffer*>(s.list->NativeHandleSlot())};
#ifdef RYGT_VR_DEV
    if (GpuTimeOn()) { // DIAG-GT7-819
        GpuTimeBegin(s);
        if (s.gpu_timing) s.gpu_timing->compute = true;
    }
#endif
    s.rendering = false;
    s.dynamic.Invalidate();
    s.pipelines.Invalidate();
    s.commands = 0;
    s.run_program = 0;
    s.run_queue = ~0u;
    s.run_texels.Clear();
    ++s.serial;
    ++s.upload_incarnation;
    ForgetBindings(s);
    s.full_barrier_mark = ~u64{0};
    s.fills.mark = ~u64{0};
    // Does the card take the list up at all, and does it get past the list's first barrier? (PERF-GT7-332)
    { const CommandMark mark{s.cmd, "list begun", std::source_location::current(), {}}; }
    // PERF-GT7-345 (SHADGT_VR_RING_OPEN: 0 a full barrier, 1 compute and copies only, 2 none): the card hung in
    // this barrier in night races. The list before ended in a full barrier on this queue, and the graphics work
    // it needs is waited for by semaphore, so there is nothing left for one here to order.
    static const int open = [] {
        const char* env = std::getenv("SHADGT_VR_RING_OPEN");
        return env && *env ? std::atoi(env) : 0;
    }();
    if (open == 0) {
        GlobalBarrier();
    } else if (open == 1) {
        constexpr auto stages =
            vk::PipelineStageFlagBits2::eComputeShader | vk::PipelineStageFlagBits2::eAllTransfer;
        const vk::MemoryBarrier2 barrier{
            .srcStageMask = stages,
            .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
            .dstStageMask = stages | vk::PipelineStageFlagBits2::eDrawIndirect,
            .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
        };
        s.cmd.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
    }
    { const CommandMark mark{s.cmd, "list past its first barrier", std::source_location::current(), {}}; }
    if (open != 0) { // as after a full barrier: the first dispatch needs none of its own
        s.full_barrier_ring = ring;
        s.full_barrier_mark = ring->Recorded();
    }
    return s;
}

void NativeRenderer::SubmitAsync() {
    if (!async) {
        return;
    }
    std::scoped_lock lock{mutex};
    if (in_async) {
        static std::atomic<u32> logged{};
        if (Sample(logged)) {
            LOG_ERROR(Render_Vulkan, "FEAT-GT7-300: graphics submitted inside compute work");
        }
        // PERF-GT7-832: the copies the open list has made so far are what those draws read too.
        if (PerFrameShadow::lane) r.scheduler.PushLane(std::exchange(PerFrameShadow::lane_needs, 0), 0);
        return;
    }
    if (++async_stats.ends % 1000 == 0) {
        LOG_WARNING(Render_Vulkan,
                    "FEAT-GT7-300: compute queue: {} lists, {} dispatches; left with the graphics: "
                    "{} for pictures, {} regions, {} fresh copies, {} write-backs, {} in use, {} after graphics work; fences "
                    "{}, {} with the graphics",
                    async_stats.submits, async_stats.taken, async_stats.pictures,
                    async_stats.region, async_stats.copies, async_stats.writeback, async_stats.held,
                    async_stats.after,
                    async_stats.fences, async_stats.graphics_fences);
    }
    if (!Ctx().async_stream.list) {
        return;
    }
    SwapAsync(true);
    Stream& s = Ctx().stream;
    GridScratch(nullptr, 0, 0);
    { const CommandMark mark{s.cmd, "list before its last barrier", std::source_location::current(), {}}; }
    GlobalBarrier();
    { const CommandMark mark{s.cmd, "list past its last barrier", std::source_location::current(), {}}; }
    // The graphics submission that is next (or being made) waits for this one.
    const u64 tick = ActiveSubmitSignal() ? ActiveSubmitSignal() : r.scheduler.CurrentTick();
#ifdef RYGT_VR_DEV
    if (s.gpu_timing) GpuTimeEnd(s, tick); // DIAG-GT7-819
#endif
    s.list->End();
    Semaphore* const second_queue = r.scheduler.SideSemaphore(); // PERF-SGT-496
    CommandRing* const lane = PerFrameShadow::lane; // PERF-GT7-832
    const u64 value =
        async->Submit(lane ? *lane : *r.scheduler.CommandThreadRing(),
                      reinterpret_cast<const vk::CommandBuffer*>(s.list->NativeHandleSlot()),
                      r.scheduler.GetWorkSemaphore()->Handle(), async_wait, second_queue ? second_queue->Handle() : vk::Semaphore{},
                      async_side_wait);
    if (lane) {
        // One that waits for the second queue's lists keeps its place: those go out in the main ring.
        r.scheduler.PushLane(async_side_wait != 0 ? r.scheduler.CommandThreadRing()->Recorded()
                                                  : std::exchange(PerFrameShadow::lane_needs, 0), async_wait);
    }
    async_side_wait = 0;
    async_waited = std::max(async_waited, async_wait);
    async_wait = 0;
    ++async_stats.submits;
    device->MarkExecuted(s.list, {async_timeline.get(), value});
    if (!s.remembered_fill_receipts.empty()) {
        Native::EnqueueRetainedReceipts(s.remembered_fill_receipts, [&](auto receipts) {
            r.scheduler.DeferPriorityOperationAt(tick, [receipts = std::move(receipts)] {
                for (const auto& receipt : receipts) receipt->Complete();
            });
        });
    }
    retired_writeback_plans.Retire(s.writeback_plan_leases, tick);
    if (auto* direct = r.buffer_cache.GetDirectMemory()) {
        direct->RetireLeasesAfterSplice(s.imported_view_leases, tick);
    }
    {
        std::scoped_lock chunk_lock{chunk_mutex};
        RetireUploadChunks(s.chunks, retiring_chunks, s.chunk_used, tick, ChunkSize());
    }
    if (Ctx().snapshot_upload_memo) Ctx().snapshot_upload_memo->Clear();
    for (auto& upload : s.flat_uploads) {
        upload.bytes.clear();
        upload.binding = {};
    }
    LeaveBindPart(s, tick);
    for (auto& snapshot : s.pooled_snapshots) {
        if (!snapshot_pool.Retire(snapshot, tick)) s.keep.push_back(std::move(snapshot));
    }
    s.pooled_snapshots.clear();
    s.keep.clear();
    s.gathers.clear();
    s.gather_max = 0;
    s.gather_bytes = 0;
    s.list = nullptr;
    s.cmd = CmdBuf{};
    ++s.serial;
    ForgetBindings(s);
    SwapAsync(false);
}

void NativeRenderer::WaitForAsync(SubmitInfo& info) {
    if (!async || async_same_queue) { // one queue: the order and the list's last barrier are enough
        return;
    }
    const u64 last = async->OpenValue() - 1;
    if (last != 0 && !async->Timeline().IsFree(last)) {
        info.AddWait(async->Timeline().Handle(), last);
        async->NoteGraphicsWait(last);
    }
}

void NativeRenderer::AsyncWaitsFor(u64 tick) {
    if (const u32 queue = async ? (CurrentAsyncQueue() != 0 ? CurrentAsyncQueue() : GridRing()) : 0; queue != 0) {
        async_after[queue] = std::max(async_after[queue], tick);
    }
}

void NativeRenderer::AsyncAfterSide(u64 value) {
    if (const u32 queue = AsyncQueueNow(); queue != 0) {
        // FIX-GT7-891: a list for the second queue still open goes out first. It waits for the main list being recorded, which waits
        // for this lane's: with the lane waiting for it, the three would wait for each other for good.
        if (Ctx().side.open && value >= Ctx().side.value) {
            std::scoped_lock lock{mutex};
            SendSide();
        }
        async_side_after[queue] = std::max(async_side_after[queue], value);
    }
}

u32 NativeRenderer::AsyncQueueNow() const {
    return async ? CurrentAsyncQueue() : 0;
}

u32 NativeRenderer::AsyncOrderQueue() const {
    const u32 queue = AsyncQueueNow();
    return queue != 0 || !async ? queue : GridRing();
}

u64 NativeRenderer::AsyncFenceValue() {
    const u32 queue = AsyncQueueNow();
    if (queue == 0 || !AsyncOn() || QueueRests(queue)) {
        return 0;
    }
    u64 after = async_after[queue];
    if (queue == AsyncCompute::cull_queue.load(std::memory_order_relaxed)) after = std::max(after, async_after[AsyncCompute::RainLane]);
    if (after > async_waited && after > async_wait && !r.scheduler.IsOwnDone(after)) {
        ++async_stats.graphics_fences;
        return 0;
    }
    // The open list's value, else the last submitted one's. Before the first list there is none (0): value 1
    // would be signalled by nobody until a list is made, so the label goes with the graphics.
    const u64 value = Ctx().async_stream.list ? async->OpenValue() : async->OpenValue() - 1;
    ++(value != 0 ? async_stats.fences : async_stats.graphics_fences);
    return value;
}

} // namespace Vulkan
