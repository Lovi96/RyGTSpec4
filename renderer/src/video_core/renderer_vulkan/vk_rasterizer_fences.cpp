// REFACTOR-SGT-308: Rasterizer's write hazards, held labels and deferred fences, moved from vk_rasterizer.cpp.
#include "ryty_gpu/ryty_vr_ab.h"
#include "ryty_gpu/ryty_vr_times.h"
#include "video_core/renderer_vulkan/vk_async_compute.h"
#include "video_core/amdgpu/guest_dispatch.h"
#include "video_core/renderer_vulkan/vk_rasterizer_internal.h"

namespace Vulkan {


// FIX-123: ranges a shader wrote recently are not read in place. The written bytes live in the
// buffer cache's copy until they are read back, and the GPU-written mark of a range can be gone
// before guest memory has them: GT Sport's compute shader 0xa82d2fe writes 64-byte records that
// dozens of later shaders read, and read in place they saw stale bytes (car screens: the car
// view blown out to white, the dashboard panel white or magenta, the white frame after picking a
// car). Writes are remembered for 250 ms by 1 KB block (reads up to 64 KB) and by 1 MB block
// (larger reads), in direct-mapped tables. -DisablePerf 145 reads them in place as before.
static bool DirectReadsRecently() {
    static const bool enabled = Common::PerfFeatureEnabled(147);
    if (!enabled) {
        return true;
    }
    const u32 last = g_last_direct_read_ms.load(std::memory_order_relaxed);
    return last != 0 && u32(NowMs() - last) < 500;
}

std::optional<std::pair<const VideoCore::Buffer*, u64>> Rasterizer::DirectReadBuffer(VAddr address,
                                                                                    u64 size) {
    // D6: a range only the CPU writes, read by the GPU in place (vertex and index buffers).
    auto* direct = buffer_cache.GetDirectMemory();
    if (!direct || size == 0 || direct->IsVolatile(address, size) ||
        !direct->EnsureImported(address, size) || buffer_cache.IsRegionGpuModified(address, size) ||
        WrittenRecently(address, size) || !DirectReadsHere() || // FIX-123, FIX-124
        buffer_cache.DirectReadHitsImage(address, size)) { // FIX-122
        return std::nullopt;
    }
    if (DirectHazardDiag()) {
        CheckInPlaceHazard("vertex/index", address, size, 0);
    }
    auto found = direct->FindBuffer(address, size);
    if (found) {
        NoteDirectRead(); // FIX-125
    }
    return found;
}

void NoteHeldLabelAbFlip() {
#ifdef RYTY_GPU
    const int mode = HeldLabelMode();
    if (mode == 1) {
        // The presenter thread only: the averaged flip interval decides (see HeldLabelMode).
        static s64 last_ns = 0;
        static double average_ms = 0.0;
        const s64 now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count();
        if (last_ns != 0) {
            const double ms = double(now_ns - last_ns) / 1e6;
            average_ms = average_ms == 0.0 ? ms : average_ms * 0.75 + ms * 0.25;
            const bool slow = g_held_slow_frames.load(std::memory_order_relaxed);
            if (slow != (slow ? average_ms > 33.0 : average_ms > 50.0)) {
                g_held_slow_frames.store(!slow, std::memory_order_relaxed);
                static u32 logged = 0;
                if (logged++ < 20) {
                    LOG_INFO(Render_Vulkan, "FIX-SGT-273: held fences {} (frames at {:.0f} ms)",
                             slow ? "batched again" : "sent at once", average_ms);
                }
            }
        }
        last_ns = now_ns;
        return;
    }
    if (mode != 2) {
        return;
    }
    static std::array<std::atomic<u64>, 2> flips{};
    static std::mutex report_mutex;
    static auto next_report = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    flips[HeldLabelAbArm()].fetch_add(1, std::memory_order_relaxed);
    std::scoped_lock lock{report_mutex};
    if (const auto now = std::chrono::steady_clock::now(); now >= next_report) {
        next_report = now + std::chrono::seconds(10);
        LOG_INFO(Render_Vulkan,
                 "FIX-SGT-273 A/B (10 s): flips with held labels sent at once {}, as before {}; "
                 "held fence submits {} / {}",
                 flips[0].exchange(0), flips[1].exchange(0), g_held_ab_submits[0].exchange(0),
                 g_held_ab_submits[1].exchange(0));
    }
#endif
}

void Rasterizer::AfterReplay(void (*call)(u64), u64 number) {
    // FIX-GT7-764: the particle programs read their emitters where the game wrote them (cs 67aa3f3c, by turns two lists),
    // so the frame's compute lists have to be done on the card too. They come first in a frame.
    AsyncCompute* const lists = native ? native->Async() : nullptr;
    if (lists) native->SubmitAsync(); // PERF-GT7-769: one still open is the frame's too
    u64 value = lists ? lists->OpenValue() - 1 : 0;
#ifdef RYGT_VR_DEV
    if (RytyVr::Ab::g_on && RytyVr::Ab::g_what == 'l' && !RytyVr::Ab::Side('l')) value = 0;
#endif
    const auto then = [call, number, lists, value] {
        if (value != 0) {
            lists->Defer(value, [call, number] { call(number); });
        } else {
            call(number);
        }
    };
    if (auto* const ring = scheduler.CommandThreadRing()) {
        ring->RecordControl([then](Scheduler&) { then(); });
    } else {
        then();
    }
}
void Rasterizer::FlushDeferredFences() {
    if (deferred_unflushed.exchange(false, std::memory_order_acq_rel)) {
        scheduler.Flush();
#ifdef RYTY_GPU
        if (native && NativeFenceBatchInterval() > 0) last_native_fence_submit_ns.store(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count(),
            std::memory_order_relaxed);
#endif
    }
}

void Rasterizer::SubmitAsyncCompute() {
#ifdef RYTY_GPU
    if (native) {
        native->SubmitAsync();
    }
#endif
}

void Rasterizer::NoteAsyncWait(VAddr address) {
#ifdef RYTY_GPU
    if (!native || native->AsyncQueueNow() == 0) {
        return;
    }
    u64 side = 0;
    {
        std::scoped_lock lk{deferred_fences_mutex};
        for (const VAddr start : {address, address - sizeof(u32)}) {
            if (const auto it = graphics_fence_ticks.find(start); it != graphics_fence_ticks.end()) {
                native->AsyncWaitsFor(it->second.second);
            }
            if (const auto it = pending_fence_side.find(start); it != pending_fence_side.end()) { // PERF-SGT-496
                side = std::max(side, it->second.value);
            }
        }
    }
    if (side != 0) native->AsyncAfterSide(side); // not under that lock: it may send a list out (FIX-GT7-891)
#endif
}

void Rasterizer::OnRecorderIdle() {
#ifdef RYTY_GPU
    if (native) {
        native->SubmitAsync(); // FEAT-GT7-300
    }
    if (native && NativeFenceBatchInterval() > 0) {
        FlushDeferredFences();
    }
    if (native) {
        native->BeginAhead(); // PERF-GT7-008
    }
#endif
}

#ifdef RYTY_GPU
/// PERF-SGT-500: a guest queue's signals are told in the order the game gave them, though two threads tell them, the graphics' and
/// the compute queue's. "This call is done", told before an older one, gives memory away that the older one is still to be
/// written to. A signal on the compute queue waits for its queue's last one with the graphics (PERF-GT7-400); this is the other
/// direction. Each waits for older ones only, and a graphics list for all compute lists begun before it is submitted, so the two
/// threads never wait for each other. Notes a new signal with the graphics; returns the number of the compute queue's signal
/// that has to be told before it. (Out of line: DeferFenceSignal keeps its PGO profile.)
[[gnu::noinline]] u64 Rasterizer::AfterLaneFences(bool compute_queue, u64 same_label) noexcept {
    const u32 queue = compute_queue ? native->AsyncOrderQueue() : 0;
    last_graphics_fence[queue] = graphics_fences_made;
    u64 before = std::max(same_label, last_lane_fence[queue]);
    if (queue != 0 && queue == AsyncCompute::cull_queue.load(std::memory_order_relaxed)) { // as PERF-GT7-756
        before = std::max(before, last_lane_fence[AsyncCompute::RainLane]);
    }
    return before;
}

/// SHADGT_GRID_LANE=2: every signal of the depth grid's queue is numbered when it is recorded and compared when it is told.
[[gnu::noinline]] void Rasterizer::WatchGridOrder(bool compute_queue, Common::UniqueFunction<void>& signal) noexcept {
    if (!AsyncCompute::GridLaneChecked() || !compute_queue || native->AsyncOrderQueue() != AsyncCompute::GridLane) {
        return;
    }
    static u64 recorded = 0; // (recorder thread)
    static std::atomic<u64> told{0}, wrong{0};
    signal = [number = ++recorded, tell = std::move(signal)]() mutable {
        if (const u64 last = told.exchange(number); last + 1 != number && ++wrong <= 20) {
            LOG_ERROR(Render_Vulkan, "PERF-SGT-500: signal {} of the depth grid's queue was told after {} (must not happen)",
                      number, last);
        }
        if (number % 5000 == 0) {
            LOG_WARNING(Render_Vulkan, "PERF-SGT-500: {} signals of the depth grid's queue told, {} out of order (must be 0)",
                        number, wrong.load());
        }
        tell();
    };
}
#endif

bool Rasterizer::DeferFenceSignal(VAddr address, Common::UniqueFunction<void>&& signal,
                                  bool compute_queue, std::span<const u8> value,
                                  bool flush) {
    // Hardware writes a fence when the work before it has finished. With readbacks pending,
    // signal after the GPU completes instead of draining the GPU now. A later write to an address
    // that already has a deferred write is deferred too, so that address keeps its order;
    // fences to other addresses are signaled immediately as before.
    // Pending GDS readbacks ride along with fences deferred for image readbacks; they do not
    // cause extra deferrals (each deferral adds a submit and a guest wait).
    // PERF-010: GPU-written pages the CPU faulted on before are read back with this fence.
    // They ride along like GDS readbacks: deferring fences for them made races slower
    // (14-18 FPS vs 20-35), as did deferring compute-queue fences for image readbacks
    // (PERF-009 v1). Compute-queue fences are only deferred to keep an address's order.
    buffer_cache.RecordHotPageReadbacks();
    // FIX-032: GT Sport's car thumbnail is drawn in passes (a silhouette, then the car) and
    // read by the CPU after a compute-queue fence. Signaled before the later passes were read
    // back, the CPU encoded the silhouette and the game stopped with "BREAK!
    // thumbnail_functions.ad:473". Compute-queue fences wait for large image readbacks too
    // (they are rare, unlike the small ones PERF-009 v1 slowed races with).
    // -DisablePerf 40 signals them right away.
    static const bool wait_large = Common::PerfFeatureEnabled(40);
    // FIX-070: small images read back every frame (GT Sport's 8x8 to 1x1 brightness chain for
    // auto exposure) no longer hold the fence. Each one deferred a fence, and every later fence
    // waited behind it (FIX-049), so the game waited for full GPU completion every frame: races
    // ran at about 30 FPS with the recorder 75-88% busy. They are read back when the GPU gets
    // there without holding anything; the game sees the value a frame later at most. Large ones
    // (car thumbnails, FIX-032) still hold the fence. -DisablePerf 93 holds fences for all.
    static const bool small_in_background = Common::PerfFeatureEnabled(93);
    if (small_in_background && !compute_queue && texture_cache.HasPendingReadbacks() &&
        !texture_cache.HasLargePendingReadbacks()) {
        texture_cache.ReleaseFinishedReadbacks();
        if (auto small = texture_cache.RecordPendingReadbacks(); !small.empty()) {
            ++background_readbacks;
            scheduler.DeferPriorityOperation([this, small = std::move(small)]() mutable {
                texture_cache.CompleteReadbacks(small);
            });
        }
    }
    const bool readbacks_pending = compute_queue
                                       ? wait_large && texture_cache.HasLargePendingReadbacks()
                                       : texture_cache.HasPendingReadbacks();
    bool address_pending;
    {
        std::scoped_lock lk{deferred_fences_mutex};
        address_pending = deferred_fence_addresses.contains(address);
    }
#ifdef RYTY_GPU
    // FEAT-GT7-300: a fence behind work on the compute queue waits for that queue only.
    const u32 async_queue = native && compute_queue ? native->AsyncQueueNow() : 0;
    if (async_queue != 0 && !readbacks_pending) {
        // PERF-GT7-400: one behind graphics work went first, of this queue or over this label: this one is told
        // after it. It went the same way before, and so did the next: under load none ever came back.
        u64 behind = last_graphics_fence[async_queue];
        if (async_queue == AsyncCompute::cull_queue.load(std::memory_order_relaxed)) { // PERF-GT7-756
            behind = std::max(behind, last_graphics_fence[AsyncCompute::RainLane]);
        }
        if (const auto it = last_label_fence.find(address); it != last_label_fence.end()) {
            behind = std::max(behind, it->second);
        }
        if (const u64 after = native->AsyncFenceValue(); after != 0) {
            RYVR_TIME('a', address);
            auto token = Common::GuestMappingWritebackGate().Capture(
                address, value.empty() ? 8 : value.size());
            std::scoped_lock lk{deferred_fences_mutex};
            ++deferred_fence_addresses[address];
            if (value.empty()) {
                pending_fence_bytes.erase(address);
            } else {
                pending_fence_bytes[address].assign(value.begin(), value.end());
            }
            ++deferred_fences;
            WatchGridOrder(compute_queue, signal);
            last_lane_fence[async_queue] = async_fence_numbers[address] = native->Async()->Defer(
                after, [this, address, behind, mapping_token = std::move(token),
                        signal = std::move(signal)]() mutable {
                    while (graphics_fences_ran.load(std::memory_order_acquire) < behind) {
                        std::this_thread::yield();
                    }
                    Common::ScopedMappingWritebackToken mapping_scope{mapping_token};
                    signal();
                    {
                        std::scoped_lock lk{deferred_fences_mutex};
                        if (--deferred_fence_addresses[address] == 0) {
                            deferred_fence_addresses.erase(address);
                            pending_fence_bytes.erase(address);
                            async_fence_numbers.erase(address);
                        }
                    }
                    --deferred_fences;
                });
            return true;
        }
    }
#endif
    // FIX-049: fences reach memory in order, as on hardware. A fence signaled now while an
    // earlier one is still deferred would let the game see the later fence first, reuse memory
    // the earlier fence's label lives in, and then have that label written over the new data:
    // in the Nurburgring benchmark a deferred label landed on a command buffer the game had
    // refilled, which stopped the emulator with "Invalid PM4 type 0" (also in runs of October 8
    // and 9). The deferred operations run in GPU order, so deferring this one keeps the order.
    // -DisablePerf 68 signals other addresses at once as before.
    static const bool keep_order = Common::PerfFeatureEnabled(68);
    const bool earlier_deferred = keep_order && deferred_fences.load() != 0;
    // D3: with direct memory the GPU reads guest memory in place, so the game may only reuse
    // it once the GPU has finished: graphics fences wait for the GPU.
    // EXP-129 (SHADGT_DIRECT_NOHOLD=1, measurement only, may render wrong): no hold.
    // =<seconds>: only after that many seconds (the race, past menus and loading).
    static const u64 no_hold_after = [] {
        const char* env = std::getenv("SHADGT_DIRECT_NOHOLD");
        return env && *env ? std::strtoull(env, nullptr, 10) : ~u64{0};
    }();
    static const auto hold_start = std::chrono::steady_clock::now();
    const bool no_hold =
        no_hold_after != ~u64{0} &&
        std::chrono::steady_clock::now() - hold_start > std::chrono::seconds(no_hold_after);
    // DIAG-130 (SHADGT_DIRECT_HOLD_COMPUTE=1): compute-queue fences wait for the GPU too.
    static const bool hold_compute = [] {
        const char* env = std::getenv("SHADGT_DIRECT_HOLD_COMPUTE");
        return env && env[0] == '1';
    }();
    // FIX-126: only the labels written between draws (EOS, WRITE_DATA) wait for the GPU; the
    // end-of-pipe fences (EOP, which pass flush) are signaled as before. Held EOPs made GT Sport's
    // frosted-glass top bar lose its blur on about one frame in five on the pre-race screen
    // (a race, so FIX-125 still holds there); races render the same without them.
    // -DisablePerf 148 holds both. DIAG-136 (SHADGT_DIRECT_HOLD_KIND=eop|labels|all) picks.
    static const int hold_kind = [] {
        const char* env = std::getenv("SHADGT_DIRECT_HOLD_KIND");
        if (env && *env) {
            return env[0] == 'e' ? 1 : env[0] == 'l' ? 2 : 0;
        }
        return Common::PerfFeatureEnabled(148) ? 2 : 0;
    }();
    const bool kind_held = hold_kind == 0 || (hold_kind == 1) == flush;
    // FIX-127: no waits while the menu bar is on screen, even when a few in-place reads slipped
    // through (planned ahead before the bar was drawn): they kept the waits on all along.
    bool direct_hold = !no_hold && (!compute_queue || hold_compute) && kind_held &&
                             buffer_cache.GetDirectMemory() != nullptr &&
                             DirectReadsRecently() && !MenuBarShown(); // FIX-125, FIX-127
#ifdef RYTY_GPU
    // Native compute also reads guest memory in place and writes counters consumed by the CPU.
    // Publish its fences only after GPU completion, so the guest cannot recycle those inputs
    // or consume stale particle counters. Early compute fences caused stretched spark geometry.
    static const bool native_hold_compute = [] {
        const char* env = std::getenv("SHADGT_NATIVE_HOLD_COMPUTE");
        return !(env && env[0] == '0');
    }();
    direct_hold = direct_hold || (native && (!compute_queue || native_hold_compute));
#endif
    if (direct_hold && MenuBarShown()) {
        // DIAG-141: fences held while the menu bar is on screen.
        static const bool diag = [] {
            const char* env = Common::DiagEnv("SHADGT_DIAG_FROSTED");
            return env && env[0] == '1';
        }();
        static std::atomic<u32> n{};
        if (diag) {
            if (const u32 c = ++n; c <= 20 || c % 1000 == 0) {
                LOG_WARNING(Render_Vulkan, "DIAG-141: fence {} held while the menu bar shows", c);
            }
        }
    }
#ifdef RYGT_VR_DEV
    if (compute_queue && RyVr::g_compute_not_held.load(std::memory_order_relaxed)) {
        return false;
    }
#endif
    if (!readbacks_pending && !address_pending && !earlier_deferred && !direct_hold) {
        return false;
    }
    // DIAG-068: why fences wait for the GPU.
    ++(readbacks_pending ? g_defer_readbacks : address_pending ? g_defer_address : g_defer_order);
    if (readbacks_pending) {
        last_readback_fence_ns.store(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count(),
            std::memory_order_relaxed);
    }
    texture_cache.ReleaseFinishedReadbacks();
    buffer_cache.ReleaseFinishedAsyncReadbacks();
    auto readbacks = texture_cache.RecordPendingReadbacks();
    auto async_readbacks = buffer_cache.TakePendingAsyncReadbacks();
    const bool brings_data = !readbacks.empty() || !async_readbacks.empty();
    if (brings_data) {
        ++readback_fences;
    }
    // PERF-SGT-496: a compute queue's signal waits for that queue's jobs on the card's second queue, too.
    u64 side = 0;
#ifdef RYTY_GPU
    u64 async_before = 0; // FEAT-GT7-300: the compute queue's fence of the same label comes first
    side = native && compute_queue ? native->SideOf(AmdGpu::t_guest_dispatch.queue) : 0;
#endif
    {
        std::scoped_lock lk{deferred_fences_mutex};
        ++deferred_fence_addresses[address];
        if (value.empty()) {
            pending_fence_bytes.erase(address);
        } else {
            pending_fence_bytes[address].assign(value.begin(), value.end());
        }
#ifdef RYTY_GPU
        if (native && native->Async()) { // FEAT-GT7-300
            auto& label = graphics_fence_ticks[address];
            ++label.first;
            label.second = scheduler.CurrentTick();
            if (const auto it = async_fence_numbers.find(address);
                it != async_fence_numbers.end()) {
                async_before = it->second;
            }
            ++async_graphics_fences[async_queue];
            ++graphics_fences_made;
            async_before = AfterLaneFences(compute_queue, async_before); // PERF-SGT-500
            WatchGridOrder(compute_queue, signal);
            if (last_label_fence.size() > 4096) {
                for (auto it = last_label_fence.begin(); it != last_label_fence.end();) {
                    if (it->second <= graphics_fences_ran.load(std::memory_order_acquire)) {
                        it = last_label_fence.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            last_label_fence[address] = graphics_fences_made;
        }
#endif
        if (side != 0) {
            pending_fence_side[address] = {side, AmdGpu::t_guest_dispatch.queue};
        } else if (!pending_fence_side.empty()) {
            pending_fence_side.erase(address);
        }
    }
    ++deferred_fences;
#ifndef NDEBUG
    const auto deferred_at = std::chrono::steady_clock::now();
#endif
#ifdef RYTY_GPU
    auto mapping_token = Common::GuestMappingWritebackGate().Capture(address, value.empty() ? 8 : value.size());
#endif
#ifdef RYTY_GPU
    // FIX-SGT-266: the work's results reach guest memory before the game sees this fence.
    if (native) native->QueueCpuWritebacks(scheduler.CurrentTick());
#endif
    scheduler.DeferSignal(
        [this, address,
#ifdef RYTY_GPU
         mapping_token = std::move(mapping_token), async_before, async_queue, counted = native && native->Async(),
#endif
#ifndef NDEBUG
         deferred_at,
#endif
         brings_data, readbacks = std::move(readbacks),
         async_readbacks = std::move(async_readbacks), signal = std::move(signal)]() mutable {
            texture_cache.CompleteReadbacks(readbacks);
            buffer_cache.CompleteAsyncReadbacks(async_readbacks);
#ifdef RYTY_GPU
            if (async_before != 0) {
                native->Async()->WaitRan(async_before);
            }
            Common::ScopedMappingWritebackToken mapping_scope{mapping_token};
#endif
            signal();
#ifdef RYTY_GPU
            if (counted) {
                graphics_fences_ran.fetch_add(1, std::memory_order_release);
            }
#endif
#ifndef NDEBUG
            RecordDeferredFenceLatency(deferred_at);
#endif
            {
                std::scoped_lock lk{deferred_fences_mutex};
                if (--deferred_fence_addresses[address] == 0) {
                    deferred_fence_addresses.erase(address);
                    pending_fence_bytes.erase(address);
                    pending_fence_side.erase(address); // PERF-SGT-496
                }
#ifdef RYTY_GPU
                if (const auto it = graphics_fence_ticks.find(address);
                    it != graphics_fence_ticks.end()) {
                    --async_graphics_fences[async_queue];
                    if (--it.value().first == 0) {
                        graphics_fence_ticks.erase(it);
                    }
                }
#endif
            }
            --deferred_fences;
            if (brings_data) {
                --readback_fences;
            }
        }, side);
    // Submit so the deferred tick can complete; the GPU thread does not wait.
    // D5: in direct mode most fences are held only to keep order (labels written by WRITE_DATA
    // between draws). Those ride the next submit, the next EOP's or the one the recorder makes
    // when it runs out of work (a game waiting for one stops sending work).
    // DIAG-134 (SHADGT_DIRECT_HOLD_FLUSH=1): held fences submit at once instead of riding the
    // next submit (D5).
    static const bool hold_flush = [] {
        const char* env = std::getenv("SHADGT_DIRECT_HOLD_FLUSH");
        return env && env[0] == '1';
    }();
#ifdef RYTY_GPU
    const bool held_flush = native && HeldLabelFlushNow(); // FIX-SGT-273
#else
    constexpr bool held_flush = false;
#endif
    bool submit_now =
        flush || hold_flush || held_flush || readbacks_pending || address_pending || !direct_hold;
#ifdef RYTY_GPU
    if (native && NativeFenceBatchInterval() > 0 && (submit_now || flush)) {
        const s64 now = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        submit_now = SubmitNativeFence(liverpool && liverpool->Pipelined(), flush, hold_flush || held_flush, readbacks_pending, address_pending,
            direct_hold, now, last_native_fence_submit_ns.load(std::memory_order_relaxed), NativeFenceBatchInterval()) ||
            (flush && Gt7SpunLabel(address)); // FIX-419-GTS: shadgt7's SpunLabel exemption
        // PERF-SGT-496: not in the middle of a row of jobs for the second queue, whose signals only that queue itself waits
        // for: the list goes out whole before the next main job, or once the recorder runs out of work.
        if (side != 0 && !readbacks_pending && native->SideOpen()) submit_now = false;
        if (submit_now) last_native_fence_submit_ns.store(now, std::memory_order_relaxed);
        // This is submission batching only: callbacks remain deferred to GPU completion.
        // Recorder idle and WaitRegMem still force submission. The source's two GT7-only
        // spun-label addresses apply to GT7 only (Gt7SpunLabel), never to GT Sport.
    }
#endif
    if (submit_now) {
#ifdef RYTY_GPU
        if (HeldLabelMode() == 2) {
            g_held_ab_submits[HeldLabelAbArm()].fetch_add(1, std::memory_order_relaxed);
        }
#endif
        scheduler.Flush();
        deferred_unflushed.store(false, std::memory_order_relaxed);
    } else {
        deferred_unflushed.store(true, std::memory_order_release);
        ++g_defer_unflushed;
    }
    return true;
}

} // namespace Vulkan
