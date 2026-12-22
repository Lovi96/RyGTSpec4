// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <condition_variable>
#include <mutex>
#include <source_location>
#include <thread>
#include <queue>

#include "common/interval_set.h"
#include "common/unique_function.h"
#include "video_core/amdgpu/regs_color.h"
#include "video_core/amdgpu/regs_primitive.h"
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
    /// FEAT-SGT-079 (free13): a fast clear the sequencer decides (native renderer, FREE=2 or 3):
    /// the CMASK/HTILE address whose pending clear the pass begin takes when it is replayed (0:
    /// none), and what is cleared if it is taken (colour: bit 0; depth: bit 0 depth, bit 1
    /// stencil). The flags above are then what holds when it is not.
    u64 clear_meta = 0;
    u32 clear_if = 0;
    u32 clear_reserved = 0;
};
static_assert(std::has_unique_object_representations_v<RenderAttachment>);

struct RenderState {
    std::array<RenderAttachment, 8> color_attachments;
    RenderAttachment depth_stencil_attachment;
    u16 width;
    u16 height;
    u16 num_layers;
    u16 num_color_attachments;

    bool operator==(const RenderState& other) const noexcept {
        return std::memcmp(this, &other, sizeof(RenderState)) == 0;
    }
};
static_assert(std::has_unique_object_representations_v<RenderState>);

struct SubmitInfo {
    std::array<vk::Semaphore, 4> wait_semas;
    std::array<u64, 4> wait_ticks;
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
    /// FEAT-SGT-079: one chunk of recorded work, published under its number by the thread that
    /// recorded it. state: 0 not there yet, 1 a chunk, 2 the run ends here.
    struct OrderedChunk {
        std::atomic<u32> state{0};
        CommandRing* ring = nullptr;
        u64 start = 0, end = 0;
        const vk::CommandBuffer* list = nullptr;
    };
    /// FEAT-SGT-079: on the command thread, runs the chunks numbered from `from` in number order,
    /// each as soon as it is published, until the entry that ends the run.
    void ReplayOrdered(OrderedChunk* table, u64 mask, u64 from, std::atomic<u64>& consumed,
                       std::atomic<u64>& waits);
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_NUMBERS=2): the order is made by the command thread from
    /// the job numbers. Each context has a queue only its owner's thread writes. With a list
    /// at the head of both, the one with the lower key (its first job) runs; with one, it runs
    /// when the other owner's mark says all its jobs queued before that first job are
    /// published. `seq` is the order the lists were published in: where the merge cannot
    /// decide or decides otherwise, the list next in `seq` runs and that is counted.
    struct MergeFollow {
        static constexpr u64 Size = 1024;
        /// FEAT-SGT-079 (S2): owners the queues, requests and stamps have room for (free52: 4, as
        /// DrawPipe::MaxOwners); `owners` is how many there are (2, or 3 with SHADGT_RECORDER_COUNT=3).
        /// Loops go by `owners`. Two owners: the two-head merge as before; more: the N-way pick.
        static constexpr u32 Owners = 4;
        u32 owners = 2; ///< set once, before the first run
        struct Entry {
            CommandRing* ring = nullptr;
            u64 start = 0, end = 0;
            const vk::CommandBuffer* list = nullptr;
            /// need: the other owner's jobs queued before `first` (two owners); needs[p]: each other owner's
            /// (free52, more than two owners; the own owner's 0).
            u64 key = 0, need = 0, seq = 0, first = 0, last = 0;
            std::array<u64, Owners> needs{};
            u64 guess = 0; ///< the submit the publishing thread expects to carry the list
            u32 tags = 0;  ///< FEAT-SGT-079 (free15): TagHud
        };
        static constexpr u32 TagHud = 1; ///< free15: a HUD list (runs after its owner's later jobs by design)
        /// free15: HUD lists run with their first job below the last job run, and of them wholly
        /// before it; kept out of the out-of-order counts and samples (counted here instead).
        std::atomic<u64> hud_late{0}, hud_late_whole{0};
        /// free15: request mark waits begun while an owner waited for had a list open / had none.
        std::array<std::atomic<u64>, 2> req_wait_open{};
        /// FEAT-SGT-079 (free16): asks made to an owner to publish its open list.
        std::atomic<u64> publish_asks{0};
        /// FEAT-SGT-079 (free17): per owner, how many of its jobs a lone list of another owner went
        /// ahead on (its mark taken as \"published\"; command thread only), and lists of the owner met
        /// afterwards holding one of those jobs (a mark that lied; must be 0).
        std::array<u64, Owners> relied{};
        std::array<std::atomic<u64>, Owners> mark_lies{};
        struct Queue {
            std::unique_ptr<Entry[]> table;
            std::atomic<u64> head{0}; ///< lists published (the owner's thread)
            std::atomic<u64> tail{0}; ///< lists run (the command thread)
        };
        std::array<Queue, Owners> queue; ///< free52: [owners..) unused (no table)
        /// Where a run ends: every queue's head when it was closed.
        struct Stop {
            std::array<std::atomic<u64>, Owners> at{}; ///< free52: at[0], at[1] were at0, at1
            std::array<std::atomic<u64>, Owners> rq_at{}; ///< FEAT-SGT-079 (S2): the request queues' heads
            std::atomic<u32> set{0};
            std::atomic<u64> opened_ns{0}; ///< FEAT-SGT-079 (S3): when the run was opened (steady clock)
            /// The main ring's owner opened it, and forgot what it had set on the primary: the command
            /// thread may submit after any list of the run (FeedIfDue).
            std::atomic<u32> cut{0};
        };
        std::unique_ptr<Stop[]> stops;
        std::atomic<u64> runs_done{0};
        u64 consumed = 0, last_job = 0; ///< command thread
        std::atomic<u64> picks{0}, waits{0}, rereads{0}, back{0};
        std::array<std::atomic<u64>, 4> fallback{}; ///< not ready, not next, same key, no number
        /// FEAT-SGT-079 (checks, 0 when in order): lists wholly before the last job run, lists
        /// whose span holds it, and lone lists a closed run took while the other owner's mark was
        /// short of their need (its earlier jobs go to a later run).
        std::atomic<u64> back_whole{0}, overlap{0}, closed_short{0};
        /// FEAT-SGT-079 (check, 0 when in order): runs closed while an owner's mark was short of
        /// its jobs before the highest job published (a list of them may land in a later run);
        /// and, in order, runs closed while that job's owner was still inside it.
        std::atomic<u64> close_short{0}, close_in_job{0};
        /// FEAT-SGT-079 (SHADGT_RECORDER_B_FOLLOW=1): the merge's pick runs even when it is not
        /// the next published, and a lone list whose other owner still has earlier jobs to
        /// publish waits for that owner's list (or its mark, or the run's close) up to
        /// FollowWaitNs, then the next published runs. Set once, before the first run.
        bool strict = false;
        static constexpr u64 FollowWaitNs = 50'000'000; ///< 50 ms
        std::atomic<u64> follow_waits{0}, follow_timeouts{0};
        /// FEAT-SGT-079 (free4, SHADGT_RECORDER_B_FREE=2 or 3): a closed run's lone list whose other
        /// owner's mark is short of its need takes that owner's lists published since the close (its
        /// heads read live), or waits for them up to FollowWaitNs, then runs as before. Set before
        /// the first run. Counted: runs extended, waits, waits that timed out.
        bool free_runs = false;
        std::atomic<u64> closed_extended{0}, closed_waits{0}, closed_wait_timeouts{0};
        /// FEAT-SGT-079 (free5): lists replayed by job number and those whose first job is below the
        /// last job already run, for FREE_ALT's phase line (taken there).
        std::atomic<u64> phase_lists{0}, phase_back{0};
        /// FEAT-SGT-079 (free8): phase_back by how the list was picked: both heads by key (lists
        /// whose job ranges interleave), a lone list of an open run by the other owner's mark, a
        /// lone list of a closed run (frozen heads, mark or a later list past the close), a lone
        /// list after a 50 ms wait timed out, publish order (no job number, not ready or timed out).
        std::array<std::atomic<u64>, 5> phase_back_why{};
        std::atomic<u64> phase_back_whole{0}; ///< free8: of phase_back, wholly before the last job run
        /// FEAT-SGT-079 (free9): the classes of list the merge cannot put in job order by key, counted
        /// as they are published: below their owner's last key (published out of that owner's own job
        /// order: they run at the raised key), with no job number, and holding jobs of the other owner
        /// between their first and last job (list granularity). Taken by the phase line.
        std::atomic<u64> phase_raised{0}, phase_unnumbered{0}, phase_spans{0};
        /// free9: the phase's first out-of-order lists, as the sequencer saw them: owner << 8 | how
        /// picked, first, last, key, the last job run before it and its owner << 1 | closed run.
        static constexpr u32 BackSamples = 6;
        std::array<std::array<std::atomic<u64>, 6>, BackSamples> back_sample{};
        std::atomic<u32> back_samples{0};
        u32 last_owner = 0; ///< free9: the owner of the list that set last_job (command thread)
        /// FEAT-SGT-079 (SHADGT_RECORDER_B_LATE_PUBLISH, test): up one when the second owner holds
        /// a list back and again when it is published (odd while one is held). A wait does not
        /// time out while one is held, nor on heads read before the last one was published.
        std::atomic<u64> late_state{0};
        /// Strict only (command thread): lists run before `consumed`, the lowest seq not run.
        std::vector<u64> ran_ahead;
        /// SHADGT_RECORDER_B_MARKS=2: which submit carried each list of a context (its lists
        /// counted from 1 in the order it published them), noted by the command thread when it
        /// makes the submit. Only the last StampSize are kept; signals only go up.
        static constexpr u64 StampSize = 4096;
        struct Stamps {
            std::unique_ptr<std::atomic<u64>[]> signal;
            std::atomic<u64> stamped{0}; ///< lists whose submit is known
            u64 executed = 0;            ///< lists run (the command thread)
        };
        std::array<Stamps, Owners> stamps; ///< free52: [owners..) without a signal table
        /// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=2, S2): requests. A small record an owner's
        /// thread writes into a queue of its own beside its lists, for the command thread to do at
        /// its place in job order. `key`: the job it goes with (an owner's keys only go up);
        /// `anchor`: the owner's list it goes before (its lists counted from 0 in publish order),
        /// so it runs once that owner's lists before `anchor` have run and before list `anchor`.
        /// Across owners it is merged by key as a list is (lower key first; alone, once the other
        /// owner's mark covers `need`, or in a closed run). `sub`: its place among the owner's
        /// requests with the same key.
        struct Request {
            u64 key = 0, anchor = 0, sub = 0;
            std::array<u64, Owners> need{}; ///< each other owner's jobs queued before `key`
            u32 kind = 0;
            std::array<u64, 3> words{};
            u64 written_ns = 0;
        };
        enum RequestKind : u32 {
            ListEnd = 1,  ///< after each list: the tick its publisher allotted, its commands
            HandOver = 2, ///< after an owner's own list end: bit 0 fed the GPU, bit 1 rotated retires
            FeedPoint = 3, ///< FEAT-SGT-079 (S4): the main ring's owner ended a long list (ChunkFlushCheck)
            KindCount = 8,
        };
        /// FEAT-SGT-079 (S4): the owner whose thread records the main ring (it alone records
        /// commands into the primary between lists, so only after its own list may it be cut).
        static constexpr u32 MainOwner = 0;
        struct Requests {
            std::unique_ptr<Request[]> table;
            std::atomic<u64> head{0}; ///< written (the owner's thread, under the renderer's order lock)
            std::atomic<u64> tail{0}; ///< run (the command thread)
            u64 prev_key = 0, sub = 0; ///< the writer's
        };
        std::array<Requests, Owners> requests;
        bool requests_on = false; ///< set once, before the first run
        /// Kinds the renderer adds (KindCount and up); run on the command thread.
        std::function<void(u32 owner, const Request&)> on_request;
        std::array<std::atomic<u64>, KindCount> req_done{};
        /// Checks (0 in order): run below the last job run; run after its owner's next list ran;
        /// run after waiting FollowWaitNs for the other owner's mark.
        std::atomic<u64> req_back{0}, req_past{0}, req_timeouts{0}, req_waits{0}, req_wait_max_ns{0};
        /// Check (0 in order): a request at an owner's head while another owner's list with a
        /// lower key was at its head (the other list runs first when it may, else the request).
        std::atomic<u64> req_cross{0};
        std::atomic<u64> handovers{0}, handover_feeds{0}, handover_rotations{0}, handover_moved{0};
        /// FEAT-SGT-079 (S3): requests written while no run was open wait for the next one; their
        /// wait is timed from the run's start, and they are counted apart (with their longest
        /// wait from being written).
        std::atomic<u64> req_parked{0}, req_parked_max_ns{0};
        /// FEAT-SGT-079 (S3): the command thread's time on requests and on resolving list marks
        /// at its submits (nanoseconds).
        std::atomic<u64> ct_request_ns{0}, ct_stamp_ns{0};
        /// FEAT-SGT-079 (S3): called on the command thread at each submit, after Stamp. Set once,
        /// before the first run; it must take no lock a recorder can hold while it waits for
        /// this thread.
        std::function<void()> on_stamp;
        /// FEAT-SGT-079 (S3): the GPU feed decided on the command thread at each hand-over
        /// record, in job order, from the commands the records carry (the recorder still feeds;
        /// this is its shadow). feed_min: 0 off. Set once, before the first run.
        u32 feed_min = 0;
        u64 ct_handover_spliced = 0, ct_fed_through = 0; ///< command thread
        std::atomic<u64> ct_would_feed{0}, recorder_feeds{0}, feed_threshold_differs{0}, feed_idle_differs{0};
        /// FEAT-SGT-079 (S3): GPU work keyed to a list (see Scheduler::ListKeyScope), when the
        /// submit that carried the list was known: as allotted, later, earlier.
        std::atomic<u64> keyed_same{0}, keyed_later{0}, keyed_earlier{0}, keyed_timeouts{0};
        /// The signal of the submit that carried list `n` (from 1) of `owner`, once stamped (any
        /// thread; a list stamped too long ago gives the latest signal, which is later).
        bool StampedSignal(u32 owner, u64 n, u64& signal) const {
            const Stamps& s = stamps[owner];
            if (!s.signal) return false;
            const u64 stamped = s.stamped.load(std::memory_order_acquire);
            if (n == 0 || stamped < n) return false;
            const u64 at = stamped - n >= StampSize / 2 ? stamped : n;
            signal = s.signal[at & (StampSize - 1)].load(std::memory_order_relaxed);
            return true;
        }
        /// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=4, S4): the GPU feed made here. At the main
        /// ring's owner's hand-over (or feed point) record, met in the run it was written in, the
        /// command thread decides from the commands of the lists run since its last submit and
        /// from what it submitted itself, and submits the primary so far with no tick (a split:
        /// Scheduler::SplitSubmit). The recorder makes no submit there. Set once, before the
        /// first run.
        bool ct_feeds = false;
        u64 unfed_commands = 0, unfed_oldest_ns = 0;  ///< command thread: since its last submit
        u64 last_submit_ns = 0, prev_interval_ns = 0; ///< command thread
        std::atomic<u64> feeds_made{0}, recorder_would{0}, feed_points{0};
        /// The command thread feeds by its own rule after any owner's list (Scheduler::FeedIfDue), not only
        /// at the main ring's owner's records. Set once, before the first run.
        bool seq_feeds = false;
        /// Labels held for the GPU (NativeRenderer::HeldLabelRide), numbered from 1. Written on the thread
        /// whose job holds one, read by the command thread at a feed.
        struct HeldLabel {
            u64 job = 0;
            u64 run = 0;  ///< the run open then, or the next: the main ring's commands before it are run by then
            u64 tick = 0; ///< the next full submit's then: it takes the label too
            bool counted = false; ///< command thread: `copies` are those recorded once its work had run
            std::array<u64, Owners> copies{}; ///< each owner's write-back copies (S5)
        };
        static constexpr u64 LabelRoom = 1024;
        std::unique_ptr<HeldLabel[]> labels;
        std::atomic<u64> labels_held{0}, labels_through{0}; ///< the last held; the last a submit carries
        bool labels_ready = false;       ///< command thread: some are, and no submit was made since
        std::atomic<bool> wb_shared{false}; ///< NativeRenderer::wb_shared_hint, for the command thread
        /// Splits, those that carried labels, those made while waiting for a list, their time; labels
        /// released by a split, by a submit.
        std::atomic<u64> splits_made{0}, label_splits{0}, splits_waiting{0}, split_ns{0};
        std::atomic<u64> rides_by_split{0}, rides_by_submit{0};
        /// Labels whose submit went before all earlier work was run, released by its tick after 100 ms (0).
        std::atomic<u64> rides_late{0};
        std::atomic<u64> labels_given_up{0}; ///< the last label released that way: none waits for it
        /// Asks the first owner to open a run (any thread). Set once, before the first run.
        std::function<void()> ask_run;
        /// Feeds the rule wanted and not made: arena binds queued and not bound yet; the record
        /// met in another run than it was written in (the main ring may have moved on).
        std::atomic<u64> refused_binds{0}, refused_run{0}, not_idle{0}, not_enough{0};
        /// Waits for work to be fed: the longest (from the oldest unsubmitted list's end record),
        /// those longer than the interval between the two submits before; work the command
        /// thread left unsubmitted when it ran out of commands with the GPU idle.
        std::atomic<u64> unfed_max_ns{0}, unfed_long{0}, stranded{0};
        /// Checks (0): a work tick handed out on the command thread, two submits handing out
        /// ticks at once, a submit with no room for the wait on the last split.
        std::atomic<u64> ct_ticks{0}, two_threads{0}, split_wait_full{0};
        std::atomic<u64> ct_feed_ns{0};
        /// Submits by cause: 0 split here, 1 plain flush, 2 with semaphores or a fence (present,
        /// labels), 3 finish, 4 a wait for a tick not submitted yet.
        std::array<std::atomic<u64>, 5> submits{};
        std::array<u64, Owners> ct_spliced{}; ///< command thread: commands of each owner's lists, in job order
        std::vector<u64> pending_ticks;  ///< command thread: ticks allotted to the lists run since the last submit
        std::atomic<u64> tick_same{0}, tick_later{0}, tick_earlier{0};
        void ResolveTicks(u64 signal) {
            for (const u64 tick : pending_ticks) {
                (tick == signal ? tick_same : tick < signal ? tick_later : tick_earlier)
                    .fetch_add(1, std::memory_order_relaxed);
            }
            pending_ticks.clear();
        }
        /// FEAT-SGT-079 (S5): write-back copies each owner recorded (its thread, at the marker
        /// after them) and the command thread met (that marker, in GPU order). Every submit with
        /// a work tick carries the recorded counts (fences and labels, Scheduler::CpuReadScope,
        /// counted apart); the command thread checks them before it submits. Set once, before
        /// the first run.
        bool s5_on = false;
        std::array<std::atomic<u64>, Owners> s5_wb_written{}, s5_wb_ran{};
        /// [0] every submit with a work tick, [1] those of fences and labels.
        std::array<std::atomic<u64>, 2> s5_cpu_submits{}, s5_cpu_early{};
        void CheckCpuRead(const std::array<u64, Owners>& written, bool fenced) {
            s5_cpu_submits[0].fetch_add(1, std::memory_order_relaxed);
            if (fenced) s5_cpu_submits[1].fetch_add(1, std::memory_order_relaxed);
            for (u32 o = 0; o < owners; ++o) { // free52: the owners there are
                if (s5_wb_ran[o].load(std::memory_order_relaxed) < written[o]) { // a copy not in this submit
                    s5_cpu_early[0].fetch_add(1, std::memory_order_relaxed);
                    if (fenced) s5_cpu_early[1].fetch_add(1, std::memory_order_relaxed);
                    break;
                }
            }
        }
        std::vector<u64> pending_guess; ///< command thread
        std::atomic<u64> guess_same{0}, guess_later{0}, guess_earlier{0};
        void Stamp(u64 signal) {
            for (u32 o = 0; o < owners; ++o) { // free52: the owners there are
                Stamps& s = stamps[o];
                u64 n = s.stamped.load(std::memory_order_relaxed);
                if (!s.signal || n == s.executed) {
                    continue;
                }
                if (s.executed - n > StampSize) {
                    n = s.executed - StampSize;
                }
                for (++n; n <= s.executed; ++n) {
                    s.signal[n & (StampSize - 1)].store(signal, std::memory_order_relaxed);
                }
                s.stamped.store(s.executed, std::memory_order_release);
            }
            for (const u64 guess : pending_guess) {
                (guess == signal ? guess_same : guess < signal ? guess_later : guess_earlier)
                    .fetch_add(1, std::memory_order_relaxed);
            }
            pending_guess.clear();
        }
    };
    MergeFollow* follow_stamps = nullptr; ///< set once, before the first list is published
    MergeFollow* follow_requests = nullptr; ///< FEAT-SGT-079 (S2): set once, before the first run
    void ReplayMerged(MergeFollow& m, u64 run);
    /// FEAT-SGT-079 (free52): ReplayMerged for more than two owners (the N-way pick).
    void ReplayMergedN(MergeFollow& m, u64 run);
    /// FEAT-SGT-079 (S2): the command thread does a request at its place.
    void RunRequest(MergeFollow& m, u32 owner, const MergeFollow::Request& request, u64 list_tail,
                    u64 run_opened_ns, u64 run);
    /// FEAT-SGT-079 (S4): before the first run. The command thread's own timeline for its
    /// splits, and where the arena binds say whether any is queued and the last one's value.
    void EnableCommandThreadFeeds(MergeFollow& m, const std::atomic<bool>* arena_queued,
                                  const std::atomic<u64>* arena_value, vk::Semaphore arena_semaphore);
    /// FEAT-SGT-079 (S4): the GPU has done everything the command thread submitted (any thread).
    bool SubmittedWorkDone();
    /// FEAT-SGT-079: called before a thread waits for the command thread to catch up: a run of
    /// ordered chunks ends first, or the command thread would go on waiting for the next chunk.
    std::function<void()> before_command_thread_wait;
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_LOCKS=1, count only): called at every submit, on the
    /// submitting thread. Set once, before the second recorder thread records.
    void (*submit_watch)() = nullptr;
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
    /// FEAT-SGT-079 (S4): a split hands out no tick, so with `ride` (NativeRenderer::HeldLabelRide; 0:
    /// none) the operation runs once the GPU reached the first submit or split that carried all work
    /// before that label. `by_split`: the same for one keyed to a list, by the list.
    void DeferPriorityOperationAt(u64 tick, Common::UniqueFunction<void>&& func, u64 ride = 0,
                                  bool by_split = false) {
        const ListKey key = ThreadListKey(); // FEAT-SGT-079 (S3)
        {
            std::unique_lock lk(priority_pending_ops_mutex);
            priority_pending_ops.emplace(std::move(func), tick, key.owner, key.list, ride,
                                         by_split && key.list != 0);
        }
        priority_pending_ops_cv.notify_one();
    }
    /// FEAT-SGT-079 (S3): while one is in scope on a thread, the priority operations it defers
    /// belong to list `list` (from 1) of `owner`'s queue: each runs once the GPU reached its tick
    /// and the submit that really carried that list (MergeFollow::Stamps), whichever is later.
    struct ListKey {
        u32 owner = 0;
        u64 list = 0; ///< 0: none
    };
    static ListKey ThreadListKey() noexcept;
    class ListKeyScope {
    public:
        ListKeyScope(u32 owner, u64 list) noexcept;
        ~ListKeyScope();
        ListKeyScope(const ListKeyScope&) = delete;
        ListKeyScope& operator=(const ListKeyScope&) = delete;

    private:
        ListKey saved;
    };
    /// FEAT-SGT-079 (S5): while one is in scope on a thread, its submits are ones the CPU reads
    /// guest memory after (fences, labels); with MergeFollow::s5_on they are checked.
    class CpuReadScope {
    public:
        CpuReadScope() noexcept;
        ~CpuReadScope();
        CpuReadScope(const CpuReadScope&) = delete;
        CpuReadScope& operator=(const CpuReadScope&) = delete;

    private:
        bool saved;
    };

    static std::mutex submit_mutex;

private:
    friend vk::CommandBuffer ReplayCommandBuffer(Scheduler& scheduler, CmdTarget target);

    void EndSession();

    u64 SubmitExecution(SubmitInfo& info);

    /// The parts that touch command buffers and the queue (the command thread, if any).
    void OpenSession();
    void CloseSession();
    void SubmitSessions(SubmitInfo& info, u64 signal_value);
    void QueueSessions(SubmitInfo& info, bool texture_manager, u64 work_tick = 0);
    /// FEAT-SGT-079 (S4): the command thread submits the sessions so far with no work tick and
    /// opens a new one. false: not made (counted).
    bool SplitSubmit(MergeFollow& m);
    /// FEAT-SGT-079 (S4, seq_feeds): the command thread, between lists in run `run`: submits what it ran if
    /// the GPU has little left to do. Any owner's list will do: nothing is asked of the recorders.
    void FeedIfDue(MergeFollow& m, u64 run, bool forced = false, bool waiting = false);
    /// The held labels whose work has all run by now: the next split or submit carries them. In run `run`,
    /// or at the full submit with tick `signal`.
    void TakeLabels(MergeFollow& m, u64 run, u64 signal = 0, u64 limit = ~u64{0});
    /// The rule of FeedIfDue, wherever the primary may be cut. idle: nothing more to run for now.
    void Feed(MergeFollow& m, bool forced, bool waiting, bool idle);
    /// Command thread, out of commands at `position`: what has run and not been sent, and labels whose
    /// work another owner still records, are looked at until they are gone, new commands come, or 20 ms.
    void FeedWhileIdle(MergeFollow& m, CommandRing& commands, u64 position, const std::stop_token& stoken);
    /// A submit this thread made: a full one (its tick) or a split (its value on the feed timeline).
    struct Sent {
        u64 value = 0;
        bool split = false;
    };
    Sent last_sent, sent_before; ///< command thread: the last two
    /// Command thread: only lists have gone into the primary since the main ring's owner last gave up what
    /// it had set there (a new session, a run it opened), so it may be cut here.
    bool primary_clean = false;
    bool SentDone(const Sent& sent);
    void NoteFed(MergeFollow& m, u64 now_ns);
    vk::CommandBuffer OpenUploadCommandBuffer();

    void CommandThread(std::stop_token stoken);
    /// MT-002: replays [start, end) of a worker ring on the command thread.
    void ReplayChunk(CommandRing& worker_ring, u64 start, u64 end);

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
    std::jthread command_thread;
    std::atomic<u64> submitted_tick{};
    // FEAT-SGT-079 (S4): the command thread's splits (their own timeline), and arena binds.
    std::unique_ptr<Semaphore> feed_semaphore;
    std::atomic<u64> feed_last{0};
    bool feed_wait_due = false; ///< command thread: the next submit waits for the last split
    /// What each submit of the command thread carried, full ones and splits, in the order made (from 1):
    /// the last held label whose work had all run, and how many of each owner's lists had. The command
    /// thread writes one a submit (some 40 a frame, 56 bytes), the completion thread reads it;
    /// `submits_made` moves at every one, and it waits there.
    struct Carried {
        std::atomic<u64> rides{0};
        std::atomic<u64> value{0}; ///< its tick, or a split's value on the feed timeline
        std::atomic<bool> split{false};
        std::array<std::atomic<u64>, MergeFollow::Owners> lists{};
    };
    std::array<Carried, 64> carried{};
    std::atomic<u64> carried_count{0}, submits_made{0};
    u64 next_carried = 1; ///< completion thread: the first submit its next operation may have gone with
    void NoteCarried(MergeFollow& m, u64 value, bool split);
    const std::atomic<bool>* arena_queued = nullptr;
    const std::atomic<u64>* arena_value = nullptr;
    vk::Semaphore arena_semaphore{};
    std::atomic<u32> submitting{0};
    std::atomic<u64> replayed_commands{};
    std::atomic<u64> replay_busy_ns{};
#ifndef NDEBUG
    std::atomic<u64> sync_waits{};
    std::atomic<u64> sync_wait_ns{};
#endif
    std::condition_variable_any event_cv;
    struct PendingOp {
        Common::UniqueFunction<void> callback;
        u64 gpu_tick;
        u32 owner = 0; ///< FEAT-SGT-079 (S3): the list it is keyed to (priority operations)
        u64 list = 0;
        u64 ride = 0;          ///< see DeferPriorityOperationAt
        bool by_split = false; ///< its list may go with a split
    };
    enum class CarriedBy : u8 { None, Submit, Split };
    /// Completion thread: waits for the submit or split that carried the operation's work, once made.
    /// None: by its tick, as an operation without a label or list (stopping, or 100 ms late).
    CarriedBy WaitCarried(const PendingOp& op, const std::stop_token& stoken);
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
