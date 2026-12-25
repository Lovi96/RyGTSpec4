// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <condition_variable>
#include <deque>
#include <mutex>
#include <source_location>
#include <thread>
#include <queue>

#include "common/interval_set.h"
#include "common/unique_function.h"
#include "video_core/amdgpu/regs_color.h"
#include "video_core/amdgpu/regs_primitive.h"
#include "video_core/renderer_vulkan/card_time.h"
#include "video_core/renderer_vulkan/sample_locations.h"
#include "video_core/renderer_vulkan/vk_command_stream.h"
#include "video_core/renderer_vulkan/vk_resource_pool.h"
#include "video_core/renderer_vulkan/vk_semaphore.h"
#include "vulkan/vulkan.hpp"

namespace tracy {
class VkCtxScope;
}

namespace Vulkan {

/// DIAG-100: every thread's stack to user\log\<file_name>, if tools\stackdump.exe is there.
void DumpThreadStacks(const wchar_t* file_name);

class Instance;

struct RenderAttachment {
    vk::ImageView image_view;
    vk::ImageLayout image_layout;
    std::array<u32, 4> clear_value;
    union {
        u32 is_clear;
        struct {
            bool has_depth;
            bool depth_clear;
            bool has_stencil;
            bool stencil_clear;
        };
    };
};
static_assert(std::has_unique_object_representations_v<RenderAttachment>);

struct RenderState {
    std::array<RenderAttachment, 8> color_attachments;
    RenderAttachment depth_stencil_attachment;
    u16 width;
    u16 height;
    u16 num_layers;
    u16 num_color_attachments;
    u16 full_detail{}; ///< GFX-GT7-428: 1: no shading rates for this pass; 2: those of soft things (PERF-GT7-845)
    u16 smooth{}; ///< FEAT-SGT-511: drawn with that many samples into SmoothMirrorPictures, averaged into these at the end
    std::array<u16, 2> unused{};

    bool operator==(const RenderState& other) const noexcept {
        return std::memcmp(this, &other, sizeof(RenderState)) == 0;
    }
};
static_assert(std::has_unique_object_representations_v<RenderState>);

struct SubmitInfo {
    std::array<vk::Semaphore, 6> wait_semas;
    std::array<u64, 6> wait_ticks;
    std::array<vk::Semaphore, 4> signal_semas;
    std::array<u64, 4> signal_ticks;
    vk::Fence fence;
    u32 num_wait_semas;
    u32 num_signal_semas;

    void AddWait(vk::Semaphore semaphore, u64 tick = 1) {
        wait_semas[num_wait_semas] = semaphore;
        wait_ticks[num_wait_semas++] = tick;
    }

    void AddSignal(vk::Semaphore semaphore, u64 tick = 1) {
        signal_semas[num_signal_semas] = semaphore;
        signal_ticks[num_signal_semas++] = tick;
    }

    void AddSignal(vk::Fence fence) {
        this->fence = fence;
    }
};

using Viewports = boost::container::static_vector<vk::Viewport, AmdGpu::NUM_VIEWPORTS>;
using Scissors = boost::container::static_vector<vk::Rect2D, AmdGpu::NUM_VIEWPORTS>;
using ColorWriteMasks = std::array<vk::ColorComponentFlags, AmdGpu::NUM_COLOR_BUFFERS>;
struct StencilOps {
    vk::StencilOp fail_op{};
    vk::StencilOp pass_op{};
    vk::StencilOp depth_fail_op{};
    vk::CompareOp compare_op{};

    bool operator==(const StencilOps& other) const {
        return fail_op == other.fail_op && pass_op == other.pass_op &&
               depth_fail_op == other.depth_fail_op && compare_op == other.compare_op;
    }
};
struct DynamicState {
    struct {
        bool viewports : 1;
        bool scissors : 1;

        bool depth_test_enabled : 1;
        bool depth_write_enabled : 1;
        bool depth_compare_op : 1;

        bool depth_bounds_test_enabled : 1;
        bool depth_bounds : 1;

        bool depth_bias_enabled : 1;
        bool depth_bias : 1;

        bool stencil_test_enabled : 1;
        bool stencil_front_ops : 1;
        bool stencil_front_reference : 1;
        bool stencil_front_write_mask : 1;
        bool stencil_front_compare_mask : 1;
        bool stencil_back_ops : 1;
        bool stencil_back_reference : 1;
        bool stencil_back_write_mask : 1;
        bool stencil_back_compare_mask : 1;

        bool primitive_restart_enable : 1;
        bool rasterizer_discard_enable : 1;
        bool cull_mode : 1;
        bool front_face : 1;

        bool blend_constants : 1;
        bool color_write_masks : 1;
        bool line_width : 1;
        bool feedback_loop_enabled : 1;
        bool sample_locations : 1; ///< NEO-GTS-508
    } dirty_state{};

    /// FEAT-SGT-088: the register versions (AmdGpu::RegVersions) the values below were last made
    /// from, 0 where they were made or changed in another way, and what else they depend on. Goes
    /// with the values when the state is copied; Invalidate leaves it, as it leaves them.
    struct MadeFrom {
        u64 viewports = 0;
        u64 depth_stencil = 0;
        u64 primitive = 0;
        u64 raster = 0;
        u64 blend = 0;
        u64 fragment_hash = 0;       ///< blend
        u32 samples = 0;             ///< raster
        bool quad_triangles = false; ///< primitive
    } made_from{};

    Viewports viewports{};
    Scissors scissors{};

    bool depth_test_enabled{};
    bool depth_write_enabled{};
    vk::CompareOp depth_compare_op{};

    bool depth_bounds_test_enabled{};
    float depth_bounds_min{};
    float depth_bounds_max{};

    bool depth_bias_enabled{};
    float depth_bias_constant{};
    float depth_bias_clamp{};
    float depth_bias_slope{};

    bool stencil_test_enabled{};
    StencilOps stencil_front_ops{};
    u32 stencil_front_reference{};
    u32 stencil_front_write_mask{};
    u32 stencil_front_compare_mask{};
    StencilOps stencil_back_ops{};
    u32 stencil_back_reference{};
    u32 stencil_back_write_mask{};
    u32 stencil_back_compare_mask{};

    bool primitive_restart_enable{};
    bool rasterizer_discard_enable{};
    vk::CullModeFlags cull_mode{};
    vk::FrontFace front_face{};

    std::array<float, 4> blend_constants{};
    ColorWriteMasks color_write_masks{};
    float line_width{};
    vk::ImageAspectFlags feedback_loop_enabled{};
    /// NEO-GTS-508: the draw's sample positions; samples 0 when its pipeline has none (static).
    SampleLocations::Pattern sample_locations{};

    /// Commits the dynamic state to the provided command buffer.
    void Commit(const Instance& instance, const CmdBuf& cmdbuf);

    /// FEAT-SGT-095: whether Commit would record anything. (Values of a test that is off stay dirty until
    /// it is on: they don't count.)
    bool Pending() const {
        const auto& d = dirty_state;
        return d.viewports || d.scissors || d.depth_test_enabled || d.depth_write_enabled ||
               (depth_test_enabled && d.depth_compare_op) || d.depth_bounds_test_enabled ||
               (depth_bounds_test_enabled && d.depth_bounds) || d.depth_bias_enabled ||
               (depth_bias_enabled && d.depth_bias) || d.stencil_test_enabled ||
               (stencil_test_enabled &&
                (d.stencil_front_ops || d.stencil_front_reference || d.stencil_front_write_mask ||
                 d.stencil_front_compare_mask || d.stencil_back_ops || d.stencil_back_reference ||
                 d.stencil_back_write_mask || d.stencil_back_compare_mask)) ||
               d.primitive_restart_enable || d.rasterizer_discard_enable || d.cull_mode || d.front_face ||
               d.blend_constants || d.color_write_masks || d.line_width ||
               (d.sample_locations && sample_locations.samples != 0);
    }

    /// Invalidates all dynamic state to be flushed into the next command buffer.
    void Invalidate() {
        std::memset(&dirty_state, 0xFF, sizeof(dirty_state));
    }

    void SetViewports(const Viewports& viewports_) {
        made_from.viewports = 0;
        if (!std::ranges::equal(viewports, viewports_)) {
            viewports = viewports_;
            dirty_state.viewports = true;
        }
    }

    void SetScissors(const Scissors& scissors_) {
        made_from.viewports = 0;
        if (!std::ranges::equal(scissors, scissors_)) {
            scissors = scissors_;
            dirty_state.scissors = true;
        }
    }

    void SetDepthTestEnabled(const bool enabled) {
        if (depth_test_enabled != enabled) {
            depth_test_enabled = enabled;
            dirty_state.depth_test_enabled = true;
        }
    }

    void SetDepthWriteEnabled(const bool enabled) {
        if (depth_write_enabled != enabled) {
            depth_write_enabled = enabled;
            dirty_state.depth_write_enabled = true;
        }
    }

    void SetDepthCompareOp(const vk::CompareOp compare_op) {
        if (depth_compare_op != compare_op) {
            depth_compare_op = compare_op;
            dirty_state.depth_compare_op = true;
        }
    }

    void SetDepthBoundsTestEnabled(const bool enabled) {
        if (depth_bounds_test_enabled != enabled) {
            depth_bounds_test_enabled = enabled;
            dirty_state.depth_bounds_test_enabled = true;
        }
    }

    void SetDepthBounds(const float min, const float max) {
        if (depth_bounds_min != min || depth_bounds_max != max) {
            depth_bounds_min = min;
            depth_bounds_max = max;
            dirty_state.depth_bounds = true;
        }
    }

    void SetDepthBiasEnabled(const bool enabled) {
        if (depth_bias_enabled != enabled) {
            depth_bias_enabled = enabled;
            dirty_state.depth_bias_enabled = true;
        }
    }

    void SetDepthBias(const float constant, const float clamp, const float slope) {
        if (depth_bias_constant != constant || depth_bias_clamp != clamp ||
            depth_bias_slope != slope) {
            depth_bias_constant = constant;
            depth_bias_clamp = clamp;
            depth_bias_slope = slope;
            dirty_state.depth_bias = true;
        }
    }

    void SetStencilTestEnabled(const bool enabled) {
        if (stencil_test_enabled != enabled) {
            stencil_test_enabled = enabled;
            dirty_state.stencil_test_enabled = true;
        }
    }

    void SetStencilOps(const StencilOps& front_ops, const StencilOps& back_ops) {
        if (stencil_front_ops != front_ops) {
            stencil_front_ops = front_ops;
            dirty_state.stencil_front_ops = true;
        }
        if (stencil_back_ops != back_ops) {
            stencil_back_ops = back_ops;
            dirty_state.stencil_back_ops = true;
        }
    }

    void SetStencilReferences(const u32 front_reference, const u32 back_reference) {
        if (stencil_front_reference != front_reference) {
            stencil_front_reference = front_reference;
            dirty_state.stencil_front_reference = true;
        }
        if (stencil_back_reference != back_reference) {
            stencil_back_reference = back_reference;
            dirty_state.stencil_back_reference = true;
        }
    }

    void SetStencilWriteMasks(const u32 front_write_mask, const u32 back_write_mask) {
        if (stencil_front_write_mask != front_write_mask) {
            stencil_front_write_mask = front_write_mask;
            dirty_state.stencil_front_write_mask = true;
        }
        if (stencil_back_write_mask != back_write_mask) {
            stencil_back_write_mask = back_write_mask;
            dirty_state.stencil_back_write_mask = true;
        }
    }

    void SetStencilCompareMasks(const u32 front_compare_mask, const u32 back_compare_mask) {
        if (stencil_front_compare_mask != front_compare_mask) {
            stencil_front_compare_mask = front_compare_mask;
            dirty_state.stencil_front_compare_mask = true;
        }
        if (stencil_back_compare_mask != back_compare_mask) {
            stencil_back_compare_mask = back_compare_mask;
            dirty_state.stencil_back_compare_mask = true;
        }
    }

    void SetPrimitiveRestartEnabled(const bool enabled) {
        if (primitive_restart_enable != enabled) {
            primitive_restart_enable = enabled;
            dirty_state.primitive_restart_enable = true;
        }
    }

    void SetCullMode(const vk::CullModeFlags cull_mode_) {
        if (cull_mode != cull_mode_) {
            cull_mode = cull_mode_;
            dirty_state.cull_mode = true;
        }
    }

    void SetFrontFace(const vk::FrontFace front_face_) {
        if (front_face != front_face_) {
            front_face = front_face_;
            dirty_state.front_face = true;
        }
    }

    void SetBlendConstants(const std::array<float, 4> blend_constants_) {
        if (blend_constants != blend_constants_) {
            blend_constants = blend_constants_;
            dirty_state.blend_constants = true;
        }
    }

    void SetRasterizerDiscardEnabled(const bool enabled) {
        if (rasterizer_discard_enable != enabled) {
            rasterizer_discard_enable = enabled;
            dirty_state.rasterizer_discard_enable = true;
        }
    }

    void SetColorWriteMasks(const ColorWriteMasks& color_write_masks_) {
        if (!std::ranges::equal(color_write_masks, color_write_masks_)) {
            color_write_masks = color_write_masks_;
            dirty_state.color_write_masks = true;
        }
    }

    void SetLineWidth(const float width) {
        if (line_width != width) {
            line_width = width;
            dirty_state.line_width = true;
        }
    }

    void SetAttachmentFeedbackLoopEnabled(const vk::ImageAspectFlags enabled) {
        if (feedback_loop_enabled != enabled) {
            feedback_loop_enabled = enabled;
            dirty_state.feedback_loop_enabled = true;
        }
    }

    /// NEO-GTS-508: every draw sets it (samples 0 for a pipeline without the state), so a
    /// pipeline with it after one without sees a change.
    void SetSampleLocations(const SampleLocations::Pattern& pattern) {
        if (sample_locations != pattern) {
            sample_locations = pattern;
            dirty_state.sample_locations = true;
        }
    }

    /// NEO-GTS-508: after an actual bind of a pipeline with the state. Commit runs before the
    /// bind, and a pipeline bound since without the state (static) made the value undefined.
    void ResendSampleLocations(const CmdBuf& cmdbuf);
};

using SessionFunc = Common::UniqueFunction<void>;
using SubmitFunc = Common::UniqueFunction<void, SubmitInfo&>;

class Scheduler {
public:
    explicit Scheduler(const Instance& instance);
    ~Scheduler();

    /// Sends the current execution context to the GPU
    /// and returns the timeline value signalled by this submission.
    u64 Flush(SubmitInfo& info, std::source_location loc = std::source_location::current());

    /// Sends the current execution context to the GPU
    /// and increments the scheduler timeline semaphore.
    void Flush(std::source_location loc = std::source_location::current());

    /// Sends the current execution context to the GPU and waits for it to complete.
    void Finish(std::source_location loc = std::source_location::current());

    /// Waits for the given tick to trigger on the GPU.
    void Wait(u64 tick, std::source_location loc = std::source_location::current());

    /// Attempts to execute operations whose tick the GPU has caught up with.
    void PopPendingOperations();

    /// Starts a new rendering scope with provided state.
    void BeginRendering(const RenderState& new_state);

    /// Ends current rendering scope.
    void EndRendering();

    /// Starts a new session.
    void BeginSession();

    /// Returns the current command buffer used for uploads. PERF-066: it runs before the
    /// session's primary command buffer, after everything submitted before it (barriers at its
    /// start and end).
    CmdBuf UploadCommandBuffer();

    /// PERF-084: from now on, Vulkan commands are recorded into a ring and replayed by a
    /// command thread, which also submits. Call once, from the thread that records.
    void EnableCommandThread();

    /// PERF-084: whether commands go through the command thread.
    bool HasCommandThread() const noexcept {
        return ring != nullptr;
    }

    /// PERF-GT7-018: the command thread's ring (nullptr without one), for lists the command
    /// thread makes and records; recorded into from the thread that records, like CommandBuffer.
    CommandRing* CommandThreadRing() const noexcept {
        return ring.get();
    }

    /// PERF-GT7-832: a ring for the lists of the card's compute queue. PushLane hands over what was recorded there since the
    /// last time. The command thread runs it between two commands of the main ring as soon as it is past `needs` (a position
    /// there) and graphics submission `after` went out; at the latest where PushLane was called, its place before.
    CommandRing* LaneRing() const noexcept {
        return lane.get();
    }
    void PushLane(u64 needs, u64 after);

    /// PERF-084: waits until the command thread replayed everything recorded so far.
    void SyncCommandThread();

    /// PERF-084: waits until the work signaling `tick` was submitted to the queue. A submission
    /// waiting for it on the same queue must not be submitted first.
    void WaitSubmitted(u64 tick);

    /// The current command buffer itself, for code that calls it directly. With a command
    /// thread, waits for it to replay everything recorded so far first.
    vk::CommandBuffer DirectCommandBuffer();

    /// PERF-066: changes with every new session.
    u64 SessionId() const noexcept {
        return session_id;
    }

    /// Sets a function to be called on every session finalization.
    void SetSessionCallback(SessionFunc&& on_session) {
        this->on_session = std::move(on_session);
    }

    /// Sets a function to be called on every scheduler submission.
    void SetSubmitCallback(SubmitFunc&& on_submit) {
        this->on_submit = std::move(on_submit);
    }

    /// PERF-SGT-496: the card's second queue (compute only). Lists for it hang on submissions of this scheduler, whose ticks
    /// then count as reached only once their list is done too (Semaphore::AttachSide). With the command thread only.
    void UseSecondQueue(vk::Queue queue);

    /// PERF-SGT-496: the second queue's timeline (nullptr without one).
    [[nodiscard]] Semaphore* SideSemaphore() const noexcept {
        return side_semaphore.get();
    }

    /// PERF-SGT-496: a list for the second queue begins; it hangs on the submission being recorded. Returns what it signals.
    u64 BeginSide();

    /// PERF-SGT-496: the submission that the list begun last hangs on.
    u64 SideTick() const noexcept {
        return side_tick;
    }

    /// PERF-SGT-496: the list begun last has ended: it goes to the second queue, where it waits for this scheduler's `tick`.
    /// Right after the submission it hangs on (SetSubmittedCallback).
    void SubmitSide(const vk::CommandBuffer* slot, u64 tick, u64 value);

    /// PERF-SGT-496: the submission being recorded waits on the card for the second queue's `value`. False, and nothing
    /// done, for the list that itself waits for this submission.
    bool WaitForSide(u64 value);

    /// PERF-SGT-496: how long the thread that sends the game's signals waited for the second queue alone, since the last time.
    double TakeSideSignalMs() noexcept {
        return double(side_signal_ns.exchange(0, std::memory_order_relaxed)) / 1e6;
    }

    /// PERF-SGT-496: from now on the card's time for each submission is taken (CardTime).
    void MeasureCard();

    /// PERF-SGT-496: what is submitted from now on belongs to this frame, in this arm (CardTime::NotCounted: none). The recorder.
    void SetCardMark(u64 frame, u32 arm) noexcept {
        card_mark.store(frame << 8 | arm, std::memory_order_relaxed);
    }

    /// PERF-SGT-496: ms of the card's work for the main queue a frame in this arm, since the last time.
    double TakeCardMs(u32 arm) {
        return card_time ? card_time->Take(arm) : 0.0;
    }

    /// PERF-SGT-496: called with the tick of each submission right after it was recorded.
    void SetSubmittedCallback(Common::UniqueFunction<void, u64>&& callback) {
        on_submitted = std::move(callback);
    }

    /// Returns the current render state.
    const RenderState& GetRenderState() const {
        return render_state;
    }

    /// Returns the current pipeline dynamic state tracking.
    DynamicState& GetDynamicState() {
        return dynamic_state;
    }

    /// Returns the current command buffer.
    CmdBuf CommandBuffer() const {
        if (CommandRing* worker = ThreadRing()) {
            return CmdBuf{worker, CmdTarget::Primary}; // MT-002
        }
        if (ring) {
            return CmdBuf{ring.get(), CmdTarget::Primary};
        }
        return CmdBuf{sessions.back().primary};
    }

    /// MT-002: commands this thread records go into `worker_ring` (a worker's own ring) until
    /// it is set back to nullptr; RecordChunk puts them into the command order.
    static void SetThreadRing(CommandRing* worker_ring) noexcept;
    static CommandRing* ThreadRing() noexcept;

    /// MT-002: a ring for one recording thread (a worker).
    std::unique_ptr<CommandRing> NewWorkerRing() const;

    /// MT-002: the command thread replays worker_ring's commands [start, end) at this point of
    /// the main ring (it waits for the worker to have recorded them). Main-ring thread only.
    void RecordChunk(CommandRing* worker_ring, u64 start, u64 end);
    /// FEAT-SGT-022: on the command thread, replays [start, end) of another ring here (from a
    /// control command recorded before that ring's end was known: the recorder's binder).
    void ReplayFrom(CommandRing& other_ring, u64 start, u64 end) {
        ReplayChunk(other_ring, start, end);
    }

    /// Returns the current command buffer tick.
    [[nodiscard]] u64 CurrentTick() const noexcept {
        return work_semaphore.CurrentTick();
    }

    /// Returns true when a tick has been triggered by the GPU.
    [[nodiscard]] bool IsFree(u64 tick) noexcept {
        if (work_semaphore.IsFree(tick)) {
            return true;
        }
        work_semaphore.Refresh();
        return work_semaphore.IsFree(tick);
    }

    /// PERF-SGT-496: whether the card's main queue is through with the tick, whatever hangs on it: whether it needs work.
    [[nodiscard]] bool IsOwnDone(u64 tick) noexcept {
        if (work_semaphore.IsOwnDone(tick)) {
            return true;
        }
        work_semaphore.Refresh();
        return work_semaphore.IsOwnDone(tick);
    }

    /// Returns the scheduler timeline semaphore.
    [[nodiscard]] Semaphore* GetWorkSemaphore() noexcept {
        return &work_semaphore;
    }

    /// Defers an operation until the gpu has reached the current cpu tick.
    /// Will be run when submitting or calling PopPendingOperations.
    void DeferOperation(Common::UniqueFunction<void>&& func) {
        std::unique_lock lk(pending_ops_mutex);
        pending_ops.emplace(std::move(func), CurrentTick());
        has_pending_ops.store(true, std::memory_order_release); // PERF-SGT-469
    }

    /// FIX-SGT-275: operations still waiting for the GPU (logged with pipeline retirement).
    size_t PendingOperationCount() {
        std::unique_lock lk(pending_ops_mutex);
        return pending_ops.size();
    }

    /// Defers an operation until the gpu has reached the current cpu tick.
    /// PERF-DIAG-007: logs GPU busy % and per-thread CPU use every 2 s (one scheduler only).
    void StartPerfMonitor();

    /// Runs as soon as possible in another thread.
    void DeferPriorityOperation(Common::UniqueFunction<void>&& func) {
        DeferPriorityOperationAt(CurrentTick(), std::move(func));
    }
    void DeferPriorityOperationAt(u64 tick, Common::UniqueFunction<void>&& func) {
        DeferPriority(std::move(func), tick, TickWithSide);
    }
    /// PERF-SGT-496: a signal of the game: once the main queue alone has done the current tick and the second queue has signaled
    /// `side` (0: nothing). Whatever frees memory uses the two above: those wait for the lists that hang on the tick, too.
    void DeferSignal(Common::UniqueFunction<void>&& func, u64 side) {
        DeferPriority(std::move(func), CurrentTick(), side);
    }

    static std::mutex submit_mutex;

    /// PERF-GT7-342: at most `depth` graphics lists are with the card; later ones wait here, so that
    /// SubmitBeforeHeld's goes before them. Call once, from the thread that records.
    void HoldLists(u64 depth);
    /// On the command thread: submits to the graphics queue before the lists held back, but after the one
    /// that signals `wait` (a list waiting for a later one of its own queue would never start).
    vk::Result SubmitBeforeHeld(const vk::SubmitInfo2& submit, u64 wait);
    /// PERF-GT7-852: the compute lanes' timeline (vk_async_compute.h), once there is one.
    std::atomic<Semaphore*> lanes_timeline{nullptr};

private:
    friend vk::CommandBuffer ReplayCommandBuffer(Scheduler& scheduler, CmdTarget target);

    void EndSession();

    u64 SubmitExecution(SubmitInfo& info);

    /// The parts that touch command buffers and the queue (the command thread, if any).
    void OpenSession();
    void CloseSession();
    void SubmitSessions(SubmitInfo& info, u64 signal_value, CardTime* timer = nullptr, CardTime::Mark mark = {});
    struct Held {
        SubmitInfo info;
        u64 value;
        std::vector<vk::CommandBuffer> buffers;
    };
    void HandOver(Held& list);
    void HandOverDue(bool all); ///< under held_mutex
    void HoldThread(std::stop_token stoken);
    void SubmitSideNow(vk::CommandBuffer cmdbuf, u64 tick, u64 value); ///< PERF-SGT-496
    void DeferPriority(Common::UniqueFunction<void>&& func, u64 tick, u64 side) {
        {
            std::unique_lock lk(priority_pending_ops_mutex);
            priority_pending_ops.emplace(std::move(func), tick, side);
        }
        priority_pending_ops_cv.notify_one();
    }
    vk::CommandBuffer OpenUploadCommandBuffer();

    void CommandThread(std::stop_token stoken);
    /// MT-002: replays [start, end) of a worker ring on the command thread.
    void ReplayChunk(CommandRing& worker_ring, u64 start, u64 end);
    void RunLane(u64 until, bool early, u64 position); ///< PERF-GT7-832, command thread

    void PriorityPendingOpsThread(std::stop_token stoken);

#ifndef NDEBUG
    void PerfMonitorThread(std::stop_token stoken);
#endif

private:
    const Instance& instance;
    Semaphore work_semaphore;
    CommandPool command_pool;
    DynamicState dynamic_state;
    SessionFunc on_session{};
    SubmitFunc on_submit{};
    struct Session {
        vk::CommandBuffer upload{};
        vk::CommandBuffer primary{};
    };
    std::vector<Session> sessions; ///< The command thread's, when there is one.
    bool session_open{};           ///< Recorder side.
    u64 session_id{};
    // PERF-084
    std::unique_ptr<CommandRing> ring;
    struct LanePart { // PERF-GT7-832
        u64 from, to, needs, after;
    };
    std::unique_ptr<CommandRing> lane;
    std::array<LanePart, 256> lane_parts{};
    u64 lane_from{}; ///< Recorder side.
    alignas(64) std::atomic<u64> lane_pushed{};
    alignas(64) std::atomic<u64> lane_ran{};
    std::jthread command_thread;
    // PERF-GT7-342; held_mutex is taken before submit_mutex
    std::atomic<u64> hold_depth{0};
    std::mutex held_mutex;
    std::condition_variable_any held_cv;
    std::deque<Held> held;
    u64 handed = 0; ///< the last value given to the card
    std::jthread hold_thread;
    std::atomic<u64> submitted_tick{};
    std::atomic<u64> replayed_commands{};
    std::atomic<u64> replay_busy_ns{};
#ifndef NDEBUG
    std::atomic<u64> sync_waits{};
    std::atomic<u64> sync_wait_ns{};
#endif
    std::condition_variable_any event_cv;
    // PERF-SGT-496
    vk::Queue side_queue;
    std::unique_ptr<Semaphore> side_semaphore;
    Common::UniqueFunction<void, u64> on_submitted{};
    u64 side_value{}; ///< what the last list begun signals
    u64 side_tick{};  ///< the submission it hangs on
    u64 side_wait{};  ///< what the submission being recorded waits for
    std::atomic<u64> side_signal_ns{};
    std::unique_ptr<CardTime> card_time;
    std::atomic<u64> card_mark{CardTime::NotCounted}; ///< frame << 8 | arm
    static constexpr u64 TickWithSide = ~u64{0}; ///< the tick as it counts, with the lists that hang on it
    struct PendingOp {
        Common::UniqueFunction<void> callback;
        u64 gpu_tick;
        u64 side = TickWithSide; ///< PERF-SGT-496: else the main queue's part of the tick, then this of the second queue
    };
    std::queue<PendingOp> pending_ops;
    // PERF-SGT-469
    std::atomic<bool> has_pending_ops{false};
    std::recursive_mutex pending_ops_mutex;
    std::queue<PendingOp> priority_pending_ops;
    std::mutex priority_pending_ops_mutex;
    std::condition_variable_any priority_pending_ops_cv;
    std::jthread priority_pending_ops_thread;
    std::jthread compile_monitor_thread; // Functional compile-core policy, independent of diagnostics.
    RenderState render_state;
    bool is_rendering = false;
    tracy::VkCtxScope* profiler_scope{};
#ifndef NDEBUG
    std::jthread perf_monitor_thread;
#endif
};

} // namespace Vulkan
