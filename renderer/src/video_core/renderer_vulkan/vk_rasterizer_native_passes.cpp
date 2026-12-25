// REFACTOR-SGT-308: NativeRenderer's command lists, rendering passes, barriers and GPU timing, moved from vk_rasterizer_native.cpp.
#include <unordered_map>
#include <atomic>

#include "ryty_gpu/ryty_vr.h"
#include "ryty_gpu/ryty_vr_ab.h"
#include "common/read_once.h"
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

void NativeRenderer::AcquireList(Stream& s) {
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
                return;
            }
        }
    }
    ApplyRingPriority(false);
    s.list = device->AcquireCommandList(Native::Rhi::CommandListLevel::Secondary);
    s.list->Begin();
    s.cmd = CmdBuf{vk::CommandBuffer{Handle<VkCommandBuffer_T>(s.list->NativeHandle())}};
}

void NativeRenderer::BeginAhead() {
    static const bool reuse = [] {
        const char* value = std::getenv("SHADGT_NATIVE_REUSE");
        return !(value && value[0] == '0');
    }();
    const bool intel = r.instance.IsIntel(), parallel = ParallelRecordingRequested();
    const bool worker = Scheduler::ThreadRing() != nullptr;
    if (!reuse || intel || parallel || worker) return;
    std::scoped_lock lock{mutex};
    const bool ring_available = RingEnabled() && r.scheduler.CommandThreadRing() && !Native::GpuCheckpoints::Requested();
    if (!NativeBeginAheadAllowed(reuse, intel, parallel, worker, Ctx().stream.list != nullptr, ring_available)) return;
    Begin();
}

CmdBuf NativeRenderer::CmdOf(Native::Rhi::CommandList& list) const {
    if (Ctx().stream.list == &list) return Ctx().stream.cmd;
    if (Ctx().hud_stream.list == &list) return Ctx().hud_stream.cmd; // GT7-UW
    if (Ctx().hud_black_stream.list == &list) return Ctx().hud_black_stream.cmd; // DLSS-GT7-001
    if (Ctx().async_stream.list == &list) return Ctx().async_stream.cmd; // FEAT-GT7-300
    ASSERT_MSG(list.NativeHandleSlot() == nullptr, "Deferred list is not the active stream");
    return CmdBuf{vk::CommandBuffer{Handle<VkCommandBuffer_T>(list.NativeHandle())}};
}

NativeRenderer::Stream& NativeRenderer::Begin() {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::Begin}; // DIAG-SGT-023
    if (in_async) {
        return BeginAsync(); // FEAT-GT7-300
    }
    // DLSS-GT7-001: work other than a HUD draw of the open batch runs after the batch.
    if (temporal.hud_batch_open && !temporal.display_draw_now) {
        CloseHudBatch();
    }
    Stream& s = Ctx().stream;
    if (s.list) {
        return s;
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
        AcquireList(s); // PERF-GT7-018
    }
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
    s.fills.mark = ~u64{0};
    // What was recorded before this list (earlier lists, the presenter) is finished first.
    GlobalBarrier();
    MakePendingMirrors(); // NAT-150: behind the barrier the list starts with anyway
    return s;
}
namespace {
constexpr u64 GridBlockSize = 0xd5c00;
constexpr u64 GridPrograms[] = {0x5ddb85fd, 0x1efca59c, 0x02fd4648, 0x1efe03c4,
                                0x929a4548, 0x580bb020, 0x496e23e1, 0xebdbf166};
} // namespace

bool NativeRenderer::LearnInplaceRange(VAddr address, u64 size, const char* what) {
    // With `mutex` held (the recorder: GridScratch, BindBuffers).
    if (!CullingRangeToLearn(address, size)) return false;
    if (!Common::LearnInplace(address, address + size)) return false;
    const u32 dropped = DropRegionsOver(address, size);
    ++buffer_generation;      // OPT-003: memos bound through a dropped region look again
    ++buffer_hard_generation; // PERF-GT7-047
    static std::atomic<u32> logged{};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 64) {
        LOG_INFO(Render_Vulkan, "FIX-SGT-329: {} {:#x}+{:#x} kept in guest memory ({} regions over "
                 "it dropped)", what, address, size, dropped);
    }
    return true;
}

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
    // FIX-SGT-329: a known place is learned again too: an unmap forgets it, and GT7 opens the
    // block at the same place after mapping that memory again.
    if (place) LearnInplaceRange(place, GridBlockSize, "GT7 occlusion block");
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
        if (!opens || (base & 0xff) != 0) {
            return std::nullopt;
        }
        // FIX-SGT-329: a block outside the listed ranges (GT7 moved it into course memory) is kept
        // in guest memory as the listed one is, before the region check: a region over it was
        // made from guest memory once, and the culling's readers (0xaca0d43e, 0xc959ee53) kept
        // reading that copy while this pass wrote its blocks back to guest memory.
        LearnInplaceRange(base, GridBlockSize, "GT7 occlusion block");
        if (RegionOver(base, GridBlockSize)) {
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
    static constinit Common::ReadOnce<bool> on_once;
    const bool on = on_once([] {
#ifdef RYGT_VR_DEV
        const char* env = std::getenv("SHADGT_DIAG_GPU_TIME"); // the VR test build too
#else
        const char* env = Common::DiagEnv("SHADGT_DIAG_GPU_TIME");
#endif
        return env && env[0] == '1';
    });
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

void NativeRenderer::GpuTimeMark(Stream& s, u32 line) {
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
    if (seg.max_prims == 0) { // no draw: the last pass's
        seg.width = s.render.width;
        seg.height = s.render.height;
        seg.layers = s.render.num_layers;
    }
    seg.closed = line;
    s.cmd.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, t->pool, t->used++);
    t->segments.emplace_back();
    t->segments.back().opened = line;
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
        if (result == vk::Result::eSuccess && t.compute) { // DIAG-GT7-819
            static u64 from = 0;
            if (t.frame >= from + 600) from = t.frame;
            for (u32 i = 0; t.frame >= 100 && t.frame < from + 3 && i + 1 < t.used && i < t.segments.size(); ++i) {
                const GpuSegment& g = t.segments[i];
                std::fprintf(stderr, "[ga] f%llu %.4f %.4f | %u>%u | %u cs %llx x%llu |%s\n", (unsigned long long)t.frame,
                             double(stamps[i] % 1000000000000ull) * period_ms, double(stamps[i + 1] - stamps[i]) * period_ms, g.opened, g.closed,
                             g.dispatches, (unsigned long long)g.max_groups_cs, (unsigned long long)g.max_groups, g.note.c_str());
            }
        } else if (result == vk::Result::eSuccess && t.used >= 2) {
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
            // FEAT-GT7-300: after each report, every list of a few frames in order.
            if (gpu_time_trace != 0) {
                --gpu_time_trace;
                u32 draws = 0, dispatches = 0, width = 0;
                for (const GpuSegment& g : t.segments) {
                    draws += g.draws;
                    dispatches += g.dispatches;
                    width = std::max(width, g.draws ? g.width : 0);
                }
                LOG_WARNING(Render_Vulkan,
                            "GPU-LIST f{} gpu {:.2f}..{:.2f} cpu {:.2f}..{:.2f} idle {:.2f} cpu-idle {:.2f}: "
                            "{} draws {} dispatches w{}",
                            t.frame, double(stamps[0]) * period_ms, double(stamps[t.used - 1]) * period_ms,
                            t.cpu_s * 1000.0, t.cpu_end_s * 1000.0, gap_ms, cpu_gap_ms, draws, dispatches, width);
            }
            if (t.frame >= gpu_time_first_frame + 3 && t.frame < gpu_time_first_frame + 5) { // DIAG-GT7-749
                static const bool on = std::getenv("SHADGT_DIAG_GPU_FRAME") != nullptr;
                for (u32 i = 0; on && i + 1 < t.used && i < t.segments.size(); ++i) {
                    const GpuSegment& g = t.segments[i];
                    std::fprintf(stderr, "[gf] f%llu %.3f %.3f | %u>%u | %u draws %ux%ux%u ps %llx | %u cs %llx | %u up %llu KB |%s\n",
                                 (unsigned long long)t.frame, double(stamps[i] % 1000000000000ull) * period_ms,
                                 double(stamps[i + 1] - stamps[i]) * period_ms, g.opened, g.closed, g.draws, g.width, g.height, g.layers,
                                 (unsigned long long)g.max_prims_ps, g.dispatches, (unsigned long long)g.max_groups_cs, g.uploads,
                                 (unsigned long long)(g.upload_bytes >> 10), g.note.c_str());
                }
            }
            if (static const bool on = std::getenv("SHADGT_DIAG_GPU_FRAME") != nullptr; on) { // DIAG-GT7-754: long steps of every picture
                for (u32 i = 0; i + 1 < t.used && i < t.segments.size(); ++i) {
                    const GpuSegment& g = t.segments[i];
                    const double ms = double(stamps[i + 1] - stamps[i]) * period_ms;
                    if (ms < (g.draws ? 2.0 : 0.6)) continue;
                    std::fprintf(stderr, "[gl] f%llu %.3f %.3f | %u>%u | %u draws %ux%ux%u ps %llx | %u cs %llx |%s\n", (unsigned long long)t.frame,
                                 double(stamps[i] % 1000000000000ull) * period_ms, ms, g.opened, g.closed, g.draws, g.width, g.height, g.layers,
                                 (unsigned long long)g.max_prims_ps, g.dispatches, (unsigned long long)g.max_groups_cs, g.note.c_str());
                }
            }
            auto& st = gpu_time_stats;
            ++st.lists;
            st.busy_ms += list_ms;
            st.max_list_ms = std::max(st.max_list_ms, list_ms);
            st.max_gap_ms = std::max(st.max_gap_ms, gap_ms);
            for (u32 i = 0; i + 1 < t.used && i < t.segments.size(); ++i) {
                const GpuSegment& g = t.segments[i];
                const u64 target = g.draws ? u64{g.width} << 32 | u64{g.height} << 8 | g.layers : 0;
                const u64 program = g.draws        ? g.max_prims_ps
                                    : g.dispatches ? g.max_groups_cs
                                                   : u64{g.opened & 0xffff} << 16 | (g.closed & 0xffff);
                auto& kind = gpu_time_kinds[{target, program, g.draws ? 1u : g.dispatches ? 2u : 0u}];
                kind.ms += double(stamps[i + 1] - stamps[i]) * period_ms;
                ++kind.count;
                kind.draws += g.draws;
                kind.dispatches += g.dispatches;
            }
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
        const double frames = double(std::max<u64>(1, frame - gpu_time_first_frame));
        gpu_time_first_frame = frame;
        std::vector<std::pair<std::array<u64, 3>, GpuKind>> kinds(gpu_time_kinds.begin(),
                                                                  gpu_time_kinds.end());
        std::ranges::sort(kinds, [](const auto& a, const auto& b) { return a.second.ms > b.second.ms; });
        double all = 0.0;
        u64 segments = 0;
        for (const auto& [key, kind] : kinds) {
            all += kind.ms;
            segments += kind.count;
        }
        LOG_WARNING(Render_Vulkan, "GPU-KINDS {:.0f} frames: {:.2f} ms a frame in {:.0f} segments, {} kinds",
                    frames, all / frames, segments / frames, kinds.size());
        static const size_t most = [] { // 70 rows hold four fifths of the time
            const char* const env = std::getenv("SHADGT_DIAG_GPU_KINDS");
            return env && *env ? std::strtoull(env, nullptr, 10) : 70;
        }();
        for (size_t i = 0; i < std::min(kinds.size(), most); ++i) {
            const auto& [key, kind] = kinds[i];
            LOG_WARNING(Render_Vulkan,
                        "GPU-KIND {:.3f} ms, {:.1f} times: {} {}x{}x{} {:#x}, {:.1f} draws, {:.1f} dispatches",
                        kind.ms / frames, kind.count / frames,
                        key[2] == 1 ? "draw" : key[2] == 2 ? "compute" : "none", key[0] >> 32,
                        key[0] >> 8 & 0xffffff, key[0] & 0xff, key[1], kind.draws / frames,
                        kind.dispatches / frames);
        }
        gpu_time_kinds.clear();
        gpu_time_trace = 200;
        gpu_timing_report = now;
    }
}

bool NativeRenderer::LdsBatchOn() {
    static constinit Common::ReadOnce<bool> on_once;
    const bool on = on_once([] { const char* p = std::getenv("SHADGT_NATIVE_LDS_BATCH");
                                return !(p && p[0] == '0'); });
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
            if (binder) {
                s.binding_commands_stale = true; // FEAT-SGT-022: the binder may be using them
            } else {
                s.bind->binding_commands.Invalidate();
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
        resumed.color_attachments[i].is_clear = false;
    resumed.depth_stencil_attachment.depth_clear = false;
    resumed.depth_stencil_attachment.stencil_clear = false;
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
    HoldOpenFeedback(Ctx().stream); // PERF-GT7-426
    // FIX-GT7-447: not into the compute queue's list (PERF-GT7-318): the graphics list, which counted, would never copy
    // them, and its glares read an old answer.
    if (occlusion && !in_async && occlusion->book.HasPending()) {
        FlushOcclusion(); // FIX-SGT-314
    }
}

#ifdef RYGT_VR_DEV
namespace RytyVr {
bool DevWord(const char* word);
}
#endif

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
    static constinit Common::ReadOnce<bool> on_once;
    const bool on = on_once([] {
        const char* env = std::getenv("SHADGT_OCCLUSION_PREDICATION");
        if (env && *env) {
            return env[0] != '0';
        }
        return occlusion_predication_default.load(std::memory_order_relaxed);
    });
    return on;
}

void NativeRenderer::OnZpassDone(VAddr address) {
    if (occlusion) {
        occlusion->book.Event(address);
    }
}

void NativeRenderer::SetPredication(const GuestPredication& predication) {
    if (!occlusion) {
        return;
    }
    auto& o = *occlusion;
    o.predicate = OcclusionQueryBook::NoSlot;
#ifdef RYGT_VR_DEV
    // DIAG-GT7-444: every tested glare drawn (word "glareall") or none (word "glarenone").
    if (RytyVr::DevWord("glareall")) return;
    if (predication.op == 1 && RytyVr::DevWord("glarenone")) {
        o.predicate = OcclusionPredication::Slots;
        o.inverted = false;
        return;
    }
#endif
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
    if (!s.list || s.rendering || s.hud || in_async) {
        return;
    }
    o.book.TakePending(o.flushes);
    const CmdBuf cmd{s.cmd};
    const vk::Buffer words{Handle<VkBuffer_T>(o.words->NativeHandle())};
#ifdef RYGT_VR_DEV
    cmd.fillBuffer(words, u64{OcclusionPredication::Slots} * sizeof(u32), sizeof(u32), 0); // DIAG-GT7-444
#endif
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
    const int mode = OcclusionMode(); // PERF-GT7-351
    if (mode == 3) {
        runs([](const auto&) { return true; }, [&](u32 first, u32 count) {
            cmd.fillBuffer(words, u64(first) * sizeof(u32), u64(count) * sizeof(u32), 1);
        });
    } else if (mode == 1) {
        const auto counted = [](const auto& f) { return f.fill == Fill::Query; };
        runs(counted, [&](u32 first, u32 count) { // a count that is not there is left at 1: drawn
            cmd.fillBuffer(words, u64(first) * sizeof(u32), u64(count) * sizeof(u32), 1);
        });
        // Before every command, not only before copies: else the copy reads the counts too early
        // (24,864 of 25,000 were not there; with this 36 of 25,000).
        barrier(vk::PipelineStageFlagBits2::eAllCommands, vk::AccessFlagBits2::eMemoryWrite,
                vk::PipelineStageFlagBits2::eAllCommands,
                vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite);
        runs(counted, [&](u32 first, u32 count) {
            cmd.copyQueryPoolResults(o.pool, first, count, words, u64(first) * sizeof(u32),
                                     sizeof(u32), vk::QueryResultFlags{});
        });
#ifdef RYGT_VR_DEV
        // SHADGT_OCCLUSION_CHECK=1: are the counts there without the wait, right away and one flush later?
        static const bool check = std::getenv("SHADGT_OCCLUSION_CHECK") != nullptr;
        if (check) {
            constexpr u32 Slots = OcclusionPredication::Slots;
            static const auto told = device->CreateBuffer({.size = Slots * 4 * sizeof(u32),
                                                           .usage = Native::Rhi::BufferUsageTransferDst,
                                                           .memory = Native::Rhi::MemoryKind::Readback,
                                                           .name = "occlusion check"});
            static std::array<std::array<bool, Slots>, 2> asked{};
            static std::array<std::array<u64, 3>, 2> sums{}; // not there, hidden, visible
            const auto* const seen = static_cast<const volatile u32*>(static_cast<const void*>(told->Mapped()));
            const auto ask = [&](u32 round, u32 first, u32 count) {
                for (u32 slot = first; slot < first + count; ++slot) { // its answer of a turn of the slots ago
                    const u32 at = (round * Slots + slot) * 2;
                    if (asked[round][slot]) ++sums[round][seen[at + 1] == 0 ? 0 : seen[at] == 0 ? 1 : 2];
                    asked[round][slot] = true;
                    const auto& n = sums[round];
                    if (const u64 all = n[0] + n[1] + n[2]; all != 0 && all % 5000 == 0) {
                        LOG_WARNING(Render_Vulkan, "PERF-GT7-351: {}: {} counts: {} hidden, {} visible, {} not there",
                                    round ? "a flush later" : "right away", all, n[1], n[2], n[0]);
                    }
                }
                cmd.copyQueryPoolResults(o.pool, first, count,
                                         vk::Buffer{Handle<VkBuffer_T>(told->NativeHandle())},
                                         u64(round * Slots + first) * 2 * sizeof(u32), 2 * sizeof(u32),
                                         vk::QueryResultFlagBits::eWithAvailability);
            };
            runs(counted, [&](u32 first, u32 count) { ask(0, first, count); });
            for (const u32 slot : o.resets) ask(1, slot, 1);
        }
#endif
    } else {
        runs([](const auto& f) { return f.fill == Fill::Query; },
             [&](u32 first, u32 count) {
                 cmd.copyQueryPoolResults(o.pool, first, count, words, u64(first) * sizeof(u32),
                                          sizeof(u32), vk::QueryResultFlagBits::eWait);
             });
    }
    runs([](const auto& f) { return f.fill == Fill::Visible; }, [&](u32 first, u32 count) {
        cmd.fillBuffer(words, u64(first) * sizeof(u32), u64(count) * sizeof(u32), 1);
    });
    if (mode == 1) { // the ones of the flush before: without the wait a reset may overtake the copy
        for (size_t i = 0; i < o.resets.size();) {
            size_t end = i + 1;
            while (end < o.resets.size() && o.resets[end] == o.resets[end - 1] + 1) ++end;
            cmd.resetQueryPool(o.pool, o.resets[i], u32(end - i));
            i = end;
        }
        o.resets.clear();
        for (const auto& f : o.flushes) {
            if (f.reset) o.resets.push_back(f.slot);
        }
    } else if (mode != 3) {
        runs([](const auto& f) { return f.reset; },
             [&](u32 first, u32 count) { cmd.resetQueryPool(o.pool, first, count); });
    }
    barrier(vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite,
            vk::PipelineStageFlagBits2::eConditionalRenderingEXT,
            vk::AccessFlagBits2::eConditionalRenderingReadEXT);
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
    vk::RenderingAttachmentInfo depth{
        .imageView = db.image_view,
        .imageLayout = db.image_layout,
        .loadOp = db.depth_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
        .storeOp = read_only_depth ? vk::AttachmentStoreOp::eNone : vk::AttachmentStoreOp::eStore,
        .clearValue = vk::ClearValue{.depthStencil = vk::ClearDepthStencilValue{
                                         .depth = std::bit_cast<float>(db.clear_value[0])}},
    };
    vk::RenderingAttachmentInfo stencil{
        .imageView = db.image_view,
        .imageLayout = db.image_layout,
        .loadOp = db.stencil_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
        .storeOp = read_only_depth ? vk::AttachmentStoreOp::eNone : vk::AttachmentStoreOp::eStore,
        .clearValue = vk::ClearValue{.depthStencil =
                                         vk::ClearDepthStencilValue{.stencil = db.clear_value[1]}},
    };
    AttachSmoothMirror(state, colors[0], depth, stencil); // FEAT-SGT-511
    const auto rates = RytyVr::PassRates(state.width, state.height, state.num_layers, db.has_depth && !state.full_detail, state.full_detail == 2); // FEAT-GT7-300
    s.cmd.beginRendering(vk::RenderingInfo{
        .pNext = rates ? &*rates : nullptr,
        .renderArea{.offset = {0, 0}, .extent = {state.width, state.height}},
        .layerCount = state.num_layers,
        .colorAttachmentCount = state.num_color_attachments,
        .pColorAttachments = colors.data(),
        .pDepthAttachment = db.has_depth ? &depth : nullptr,
        .pStencilAttachment = db.has_stencil ? &stencil : nullptr,
    });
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

/// PERF-GT7-426: the pass that read its own depth is over: the layout change back waits for the next command.
void NativeRenderer::HoldOpenFeedback(Stream& s) {
    if (!s.fb_open) return;
    s.fb_open = false;
    s.fb_held = true;
    s.buffers_written = true; // as after each such draw before
    if (CommandRing* ring = s.cmd.Ring()) ring->SetPreRecord(&FlushFeedbackHold, &s);
}

void NativeRenderer::ReleaseFeedbackHold(Stream& s) {
    if (s.fb_open) {
        if (s.rendering) {
            s.cmd.endRendering();
            s.rendering = false;
        }
        HoldOpenFeedback(s);
    }
    if (!s.fb_held) return;
    if (CommandRing* ring = s.cmd.Ring()) ring->SetPreRecord(nullptr, nullptr);
    FlushFeedbackHold(&s);
}

bool NativeRenderer::BarrierForFill(Stream& s, const Native::ImageEntry* to, std::span<const Native::ImageEntry* const> from) {
    // PERF-GT7-860 (SHADGT_VR_JOIN_CLEARS=1; off: pictures -1.4 % +-0.4 at Suzuka, -2.1 % +-1.2 in Tokyo, both in rain): the card drained for each clear before a race frame's
    // particles and for each copy of a target into the texture over its memory, with nothing between them.
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_VR_JOIN_CLEARS");
        return env && env[0] == '1';
    }();
    auto& run = s.fills;
    CommandRing* const ring = s.cmd.Ring();
    const auto in = [](const auto& list, const Native::ImageEntry* entry) { return std::ranges::find(list, entry) != list.end(); };
    const bool joined = on && ring && run.ring == ring && run.mark == ring->Recorded() && !s.rendering && !s.open_writeback &&
                        run.written.size() < run.written.capacity() && run.read.size() + from.size() <= run.read.capacity() &&
                        !in(run.written, to) && !in(run.read, to) &&
                        std::ranges::none_of(from, [&](const Native::ImageEntry* entry) { return in(run.written, entry); }) &&
                        RytyVr::Ab::Side('g');
    if (!joined) {
        GlobalBarrier();
        run.written.clear();
        run.read.clear();
    }
    run.mark = ~u64{0}; // until FillRecorded
    run.written.push_back(to);
    if (from.size() <= run.read.capacity() - run.read.size()) {
        run.read.insert(run.read.end(), from.begin(), from.end());
        run.ring = ring;
    } else {
        run.ring = nullptr; // too many to remember: the next one takes its barrier
    }
    return !joined;
}

void NativeRenderer::FillRecorded(Stream& s) {
    if (s.fills.ring) s.fills.mark = s.cmd.Ring()->Recorded();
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
    if (s.open_writeback) CloseWriteback(s); // PERF-GT7-833
    EndRendering(0, where);
    ++s.resource_recording_serial;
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
    if (!repeat) {
        // PERF-GT7-342: the ring's list between graphics lists does not wait for what they draw. What it
        // needs of them it waits for by semaphore (async_wait), as on a queue of its own.
        const bool beside = in_async && async_same_queue;
        const vk::MemoryBarrier2 barrier{
            .srcStageMask = beside ? vk::PipelineStageFlagBits2::eComputeShader |
                                         vk::PipelineStageFlagBits2::eAllTransfer
                                   : vk::PipelineStageFlags2{vk::PipelineStageFlagBits2::eAllCommands},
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
    GpuTimeMark(s, where.line()); // DIAG-GT7-001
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

// PERF-GT7-319 (SHADGT_COMPUTE_BARRIERS=1): the barrier between two dispatches when only dispatches were
// recorded since the last full one: compute and copies wait for compute and copies. What was noted as written
// stays noted, so the next draw asks for a full barrier, whose first scope takes in all of them.
bool NativeRenderer::ComputeBarrier(Stream& s, bool recorded) {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_COMPUTE_BARRIERS");
        return env && env[0] == '1';
    }();
    if (!on || recorded || s.commands == 0 || s.run_commands != s.commands ||
        s.run_serial != s.resource_recording_serial || s.rendering || s.fb_held || !writebacks.empty() ||
        !s.attach_dirty.entries.empty()) {
        return false;
    }
    EndRendering();
    ++s.resource_recording_serial;
    constexpr auto stages =
        vk::PipelineStageFlagBits2::eComputeShader | vk::PipelineStageFlagBits2::eAllTransfer;
    const vk::MemoryBarrier2 barrier{
        .srcStageMask = stages,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = stages,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
    };
    s.cmd.pipelineBarrier2(vk::DependencyInfo{
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &barrier,
    });
    GpuTimeMark(s, __LINE__);
    s.run_texels.Clear();
    return true;
}

void NativeRenderer::PassBarrier(std::source_location where) {
    Stream& s = Ctx().stream;
    EndRendering(0, where);
    // PERF-GT7-734 (SHADGT_TARGET_ORDER): NVIDIA's cards draw into a picture in the order of the commands, across passes too.
    // The pictures stay marked as drawn, so whatever reads them still waits. Vulkan itself asks for the barrier.
    static const bool order_only = [this] {
        const char* env = std::getenv("SHADGT_TARGET_ORDER");
        return !(env && env[0] == '0') && r.instance.GetVendorID() == 0x10DE;
    }();
    if (order_only && RytyVr::SceneRuns() && RytyVr::Ab::Side('o')) {
        NATIVE_DIAGNOSTIC(++stats.passes_unblocked);
        return;
    }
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
