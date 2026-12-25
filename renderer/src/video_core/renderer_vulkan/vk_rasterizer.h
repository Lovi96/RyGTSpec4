// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <deque>
#include <memory>

#include "common/diagnostics.h"
#include "common/recycling_pool.h"

#include <optional>
#include <span>

#include <array>
#include <chrono>
#include <unordered_map>
#include <unordered_set>
#include <tsl/robin_map.h>
#include "common/fast_hash.h"
#include "common/recursive_lock.h"
#include "common/shared_first_mutex.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "common/read_capture.h"
#include "video_core/page_manager.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/stage_contents.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/texture_cache.h"
#ifdef RYTY_GPU
#include "ryty_gpu/ryty_gts_dlss.h"
#endif

namespace AmdGpu {
struct Liverpool;
struct SeenRegs;
}

namespace Core {
class MemoryManager;
}

namespace Vulkan {

class GraphicsPipeline;
class Runtime;
class NativeRenderer;

#ifdef SHADGT_DIAGNOSTICS
// NAT-130, DIAG-168 (SHADGT_TRACE_RANGE): checked by each traced-range test before the range is
// read (PERF-SGT-368).
inline constinit Common::DiagSwitch g_trace_range{[] {
    const char* env = Common::DiagEnv("SHADGT_TRACE_RANGE");
    return env && *env;
}};
#endif

class Rasterizer {
public:
    explicit Rasterizer(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
                        AmdGpu::Liverpool* liverpool);
    ~Rasterizer();

    [[nodiscard]] Scheduler& GetScheduler() noexcept {
        return scheduler;
    }

    [[nodiscard]] Runtime& GetRuntime() noexcept {
        return runtime;
    }

    [[nodiscard]] VideoCore::BufferCache& GetBufferCache() noexcept {
        return buffer_cache;
    }

    [[nodiscard]] VideoCore::TextureCache& GetTextureCache() noexcept {
        return texture_cache;
    }
#ifdef RYTY_GPU
    GtsDlssPass& GetTemporalDlss() { return temporalDlss; }
#endif

    /// PERF-047: a direct draw's pipeline, selected on the command thread as it decodes the
    /// draw, with the user data each stage's specialization was decided on.
    struct SelectedStage {
        bool present{};
        VAddr pgm_base{};
        u32 num_user_data{};
        std::array<u32, Shader::NUM_USER_DATA_REGS> user_data{};
        std::vector<u32> flattened;
        /// FIX-077: a copy of the cache's info, made under the lookup lock the first time the
        /// command thread selects it, so the recorder makes its shadow without taking the lock.
        std::shared_ptr<const Shader::Info> seed;
        /// FEAT-SGT-094 (a pixel stage selected by SelectSeenAhead, else 0): one number for as long
        /// as its program, registers and flattened user data stay the same from draw to draw.
        u64 run{};
        bool same_run{}; ///< the draw before's
        StageContents contents; ///< PERF-SGT-490
    };
    /// PERF-SGT-491: the vertex attributes' V#s as the game has them in memory, read by the command thread.
    struct SelectedVertices {
        u64 number{}; ///< of them all, addresses and sizes too (0: not read)
        u32 count{};
        std::array<AmdGpu::Buffer, 24> sharps;
    };
    struct SelectedPipeline {
        SelectedPipeline() = default;
        SelectedPipeline(const SelectedPipeline&) = delete;
        SelectedPipeline& operator=(const SelectedPipeline&) = delete;
        // PERF-SGT-491: what the recorder reads of every draw comes first, in two cache lines; it lay spread over the
        // whole 2 KB, and each line comes from the command thread's core.
        std::array<std::shared_ptr<const void>, 3> keepalive;
        const GraphicsPipeline* pipeline{};
        /// FEAT-SGT-083: the draw's identity tag as SelectSeenAhead saw it (0: none), for the
        /// recorder's retained draws.
        u64 seen_tag{};
        /// PERF-055: a direct dispatch's compute pipeline (then `pipeline` is unused).
        bool is_compute{};
        /// PERF-068: a quad list's pipeline when the recorder tessellates its quads (the
        /// triangle one is `pipeline`); the recorder decides which it draws with.
        bool is_quad_list{};
        /// PERF-GT7-031: selected for an indirect draw with these base vertex and instance
        /// SGPRs; the recorder takes it only for the same ones.
        bool indirect{};
        /// PERF-GT7-384: the selection before it with other user data: the same pictures, samplers,
        /// vertex buffers and shader variants.
        bool repeats{};
        bool other_textures{}; ///< PERF-GT7-389: the same but for pictures and samplers
        bool other_vertices{}; ///< PERF-GT7-404: and for the vertex buffers
        bool other_pictures{}; ///< PERF-GT7-768: with other_textures: a picture or sampler did change
        bool other_eye{}; ///< PERF-GT7-714: repeats, the same buffers too, and a vertex word went from 0 to 1
        /// FEAT-SGT-083: SHADGT_RETAINED_AB's verify phase (the recorder checks its hits).
        bool retained_verify{};
        u16 vertex_sgpr_offset{};
        bool has_vertices{}; ///< `vertices` was read (NoteContents)
        u32 instance_sgpr_offset{};
        /// Which of `stages` are there, a bit each (NoteContents; AllStages: not said). The recorder asks this first:
        /// the places of the others lie in cache lines of their own on the command thread's core.
        u32 present{AllStages};
        static constexpr u32 AllStages = ~0u;
        const ComputePipeline* compute{};
        const GraphicsPipeline* quad_tess_pipeline{};
        std::array<SelectedStage, Shader::MaxStageTypes> stages{};
        SelectedVertices vertices; ///< PERF-SGT-491
        std::array<SelectedStage, Shader::MaxStageTypes> quad_tess_stages{};
        /// By the command thread, before the recorder gets it.
        void NoteContents() {
            present = 0;
            for (u32 i = 0; i < stages.size(); ++i) present |= u32(stages[i].present) << i;
            has_vertices = vertices.number != 0;
        }
    };
    /// PERF-GT7-125: a selection stays where it was made (about 1.4 KB of stage arrays); the
    /// command thread, the draw's job and the recycler pass its pointer. By value it was moved
    /// whole four times a draw, twice on each thread.
    using SelectedPipelinePtr = std::unique_ptr<SelectedPipeline>;
    /// PERF-047: whether pipelines are selected on the command thread (draw pipe on and
    /// -DisablePerf 59 not given).
    bool SelectsPipelinesAhead() const;
    /// PERF-047: on the command thread, for a direct draw it is decoding. Nothing for draws the
    /// recorder filters out or whose pipeline depends on the recorder's state (quad lists).
    /// PERF-GT7-031: `indirect`: for an indirect draw, with its parameters.
    /// PERF-SGT-484: `capture`: what a full selection leaves for a record of it, taken under the lookup lock:
    /// the infos it matched (pinned) and their fetch layouts, before another thread's lookup.
    struct SeenCapture {
        std::array<const Shader::Info*, Shader::MaxStageTypes> infos{};
        std::array<std::shared_ptr<const Shader::Gcn::FetchShaderData>, Shader::MaxStageTypes> fetch{};
        bool legacy{};
        bool taken{};
        /// The comparisons of recognised draws (SHADGT_SEEN_VERIFY=1, SHADGT_SEEN_SELECT=2): the pipeline the record
        /// has, and whether the draw fits that one's shader variants too when the lookup chose another.
        const GraphicsPipeline* compare{};
        bool also_fits{};
    };
    /// PERF-GT7-384: `repeats`: only user data was written since the draw before it.
    SelectedPipelinePtr SelectPipelineAhead(
        const DrawIndirectParams* indirect = nullptr, bool repeats = false, u64 state = 0,
        SeenCapture* capture = nullptr);
    /// PERF-GT7-384 (command thread, under the lookup lock): the last selection for this draw's user
    /// data; false: another variant, picture or vertex buffer (selected the usual way).
    bool RepeatSelection(SelectedPipeline& selected, bool& other_textures);
    struct RepeatRules {
        u64 identity = 0;
        std::vector<u32> same;                       ///< bits of the flat words that must not change
        std::vector<u32> tables;                     ///< of those, the ones not of a picture or sampler
        std::vector<u32> pictures;                   ///< PERF-GT7-768: and the ones of a picture or sampler
        std::vector<u32> bases;                      ///< bits of the buffers' addresses
        std::vector<std::pair<u16, u16>> addresses;  ///< buffers' addresses: may, but not to or from 0
    };
    struct {
        const GraphicsPipeline* pipeline = nullptr;
        std::shared_ptr<const void> keepalive;
        std::array<std::vector<u32>, Shader::MaxStageTypes> flat;
        std::array<const RepeatRules*, Shader::MaxStageTypes> rules{};
        std::unordered_map<const Shader::Info*, RepeatRules> known;
        u64 key = 0; ///< PERF-GT7-761: 0 of a direct draw, else the indirect one's registers
    } last_selection;
    /// PERF-GT7-396: what of a stage's flat words decides which variant and pipeline a draw gets: formats and
    /// kinds, not which picture or buffer.
    struct ChoiceRules {
        struct Zeros { ///< a value over up to four words that is zero in both or in neither
            std::array<u16, 4> at{};
            std::array<u32, 4> bits{};
        };
        u64 identity = 0;
        u32 flat_words = 0;
        std::vector<std::pair<u32, u32>> same; ///< a word's place and its bits that count
        std::vector<Zeros> zeros;
        std::vector<std::array<u16, 3>> sizes; ///< PERF-GT7-719: a buffer's first three words: none, bound empty or neither
    };
    /// A pipeline chosen for a state of the registers, with a hash of the words it was chosen by.
    struct Choice {
        const GraphicsPipeline* pipeline = nullptr;
        std::shared_ptr<const void> keepalive;
        std::array<const RepeatRules*, Shader::MaxStageTypes> repeat_rules{};
        std::array<const ChoiceRules*, Shader::MaxStageTypes> rules{};
        std::array<u64, Shader::MaxStageTypes> hash{};
        s64 made = 0;
        u64 unmaps = 0;
    };
    struct StateHash { ///< a register state's hash is one already
        size_t operator()(u64 state) const noexcept { return size_t(state); }
    };
    tsl::robin_map<u64, std::vector<Choice>, StateHash> choices;
    std::array<const Shader::Info*, Shader::MaxStageTypes> refreshed{}; ///< whose user data was read for this draw
    std::unordered_map<const Shader::Info*, ChoiceRules> choice_rules;
    /// Command thread, under the lookup lock: a choice made in the last half second for this state.
    bool RememberedSelection(SelectedPipeline& selected, u64 state);
    void RememberSelection(const SelectedPipeline& selected, u64 state);
    /// PERF-055: the same for a direct dispatch it is decoding (-DisablePerf 66: none).
    SelectedPipelinePtr SelectComputePipelineAhead();
    /// FEAT-SGT-080 (SHADGT_SEEN_SELECT=1): on the command thread, a direct draw's selection: the
    /// one stored for its identity tag when its registers and descriptors are as then, else
    /// SelectPipelineAhead (and that is stored). written: what of the registers was written since
    /// the last call (cleared here).
    SelectedPipelinePtr SelectSeenAhead(u64 tag, AmdGpu::SeenRegs& written);
    static bool SeenSelectOn();
    /// PERF-SGT-484, 485 (SHADGT_SEEN_PLAN): 0 off; 1 (the default) on; 2 on and off in turns of 16
    /// frames. And the parts of it that are on (AmdGpu::SeenLean).
    static u32 SeenPlanMode();
    static u32 SeenPlanParts();
    /// PERF-SGT-484: a line's figures of the seen draws' check since the last one (command thread).
    struct SeenPlanStats {
        std::array<u64, 2> hits{};      ///< of the draws checked in full, of those by their plans first
        std::array<u64, 2> hit_ticks{};
        u64 by_plans{}; ///< of the second: the plans' key was the record's
        u64 unlike{};   ///< it was not, and the full check held
        u64 faults{};   ///< a plan's read faulted
        u64 given_up{}; ///< records that go by the full check from then on
        u64 checked{};  ///< hits by the plans that were checked in full as well
        u64 differed{}; ///< of them, the full check did not hold (must be 0)
        u64 words{};    ///< of them, a copied word was another (the game may write one in between)
        u64 plans{}, plan_bytes{}, stages{}, unplanned{}, odd{}; ///< so far
        std::array<u64, 8> odd_kinds{}; ///< stages by StagePlan::OddKind, so far
        double ticks_per_us{1.0};
    };
    SeenPlanStats TakeSeenPlanStats();
    /// NAT-030: on a game job thread whose registers Liverpool::SetThreadDrawState installed,
    /// the built pipeline of its draw, or nullptr (special draws, quad lists, not built yet).
    const GraphicsPipeline* LookupJobPipeline(std::shared_ptr<const void>& keepalive,
                                              const char** miss = nullptr);
    /// NAT-032: a hash of the resource descriptors (V#, T#, S#) the stages read for a draw.
    static u64 SharpsHash(std::span<const Shader::Info* const> stages);
    /// NAT-032: right after LookupJobPipeline found a pipeline, the sharps its draw reads, as
    /// the job thread sees them.
    static u64 JobSharpsHash();
    /// NAT-032 (shadow mode): the guest packet of the draw this thread records now.
    static inline thread_local const void* t_draw_packet = nullptr;
    /// PERF-062 (command thread): hashes the pages of the selected draw's read-only buffers for
    /// the upload epoch it is decoded in.
    void HashDrawPagesAhead(const SelectedPipeline& selected, u32 epoch);
    /// PERF-063 (command thread): copies into the capture the unprotected guest pages the
    /// selected draw or dispatch reads (buffers, vertex buffers and their V# tables, textures,
    /// the index buffer). False when that is not known for all of them; the work is then not
    /// covered by the capture.
    bool CaptureDrawReads(const SelectedPipeline& selected, Common::ReadCapture& capture,
                          VAddr index_address, u64 index_size);
    /// PERF-063: why the last CaptureDrawReads returned false.
    const char* CaptureFailure() const {
        return capture_failure ? capture_failure : "draw not captured";
    }
    /// PERF-063 (command thread): the same for one guest range (a DMA source).
    bool CaptureGuestRange(Common::ReadCapture& capture, VAddr address, u64 size);
    /// PERF-070
    VideoCore::PageManager& GetPageManager() {
        return page_manager;
    }
    void WaitForGuard(VAddr page);
    void NoteGuardDropped() {
        guards_dropped.fetch_add(1, std::memory_order_relaxed);
    }
    u64 TakeGuardsDropped() {
        return guards_dropped.exchange(0);
    }
    /// PERF-070 (command thread): the buffer ranges the last captured draw writes.
    std::span<const std::pair<VAddr, u64>> CaptureWrites() const {
        return capture_writes;
    }

    /// PERF-069 (any thread): whether a CPU write to the page goes unnoticed.
    bool IsUnwatchedPage(VAddr page) const {
        return page_manager.IsUnwatched(page);
    }
    /// PERF-063 (any thread): fences waiting for the GPU to finish (deferred) right now.
    bool DeferredFencesPending() const noexcept {
        return deferred_fences.load(std::memory_order_acquire) != 0;
    }
    /// PERF-063 (any thread): when a fence last waited for readbacks (steady clock ns), or 0.
    s64 LastReadbackFenceNs() const noexcept {
        // An early fence skips the deferral that notes readbacks: images queued for download
        // count too.
        return std::max(last_readback_fence_ns.load(std::memory_order_relaxed),
                        texture_cache.LastReadbackQueuedNs());
    }
    /// PERF-063: a CPU fault on a game thread; waits while work the game was told is done
    /// (an early fence) and that reads the page is not recorded yet.
    void WaitForEarlyFences(VAddr page);

    /// PERF-067: the shader buffers of a draw or dispatch, obtained on the buffer stage
    /// thread ahead of the recorder, in the order BindBuffers obtains them.
    struct BufferPlan {
        struct Entry {
            VAddr address;
            u32 size;
            bool written;
            bool texel;
            const VideoCore::Buffer* buffer;
            u64 offset;
            bool overlapped; // PERF-079: images lie over it
        };
        std::vector<Entry> entries;
        VideoCore::BufferCache::AheadUploads uploads;
        u64 generation{};
        size_t next{};
        u64 labels_done{};   // PERF-082: label writes the recorder had run when planned
        u64 labels_pushed{}; // and the ones pushed by then
        bool vertices{};     // MT-004: the vertex buffers lead the entries
        bool index{};        // MT-005: then the index buffer
        u64 seq{};           // MT-007: the stage's number for the job
    };
    /// PERF-067 (buffer stage thread): obtains what it can of the selected draw's shader
    /// buffers. False when it stopped early (the recorder obtains the rest, and must have
    /// recorded this draw before the stage goes on).
    bool PrepareBuffersAhead(const SelectedPipeline& selected, BufferPlan& plan,
                             VAddr index_address = 0, u32 index_bytes = 0,
                             bool order_only = false);
    /// R5 (stage dispatcher, in job order): numbers the job and lists the ranges it writes.
    void OrderBuffersAhead(const SelectedPipeline& selected, BufferPlan& plan);
    /// PERF-067 (recorder): around the draw the plan was made for.
    void SetBufferPlan(BufferPlan* plan) {
        BufferPlan*& current = Rec().buffer_plan;
        if (!plan && current && current->seq) {
            // MT-007: this job's writes are registered now.
            // FEAT-SGT-022 step 3: an ordered-post step (two recorders must not move it back).
            recorded_seq.store(current->seq, std::memory_order_release);
        }
        current = plan;
    }

    /// PERF-063 (recorder): the capture of the job being recorded, or null.
    void SetReadCapture(const Common::ReadCapture* capture) {
        read_capture = capture;
        buffer_cache.SetReadCapture(capture);
        Common::t_read_capture = capture;
    }

    /// PERF-062 (recorder): the upload epoch of the draw being recorded (0 after it).
    void SetDrawEpoch(u32 epoch) {
        buffer_cache.SetDrawEpoch(epoch);
    }
    /// PERF-047: on the recorder thread, around the draw it selected the pipeline for.
    /// PERF-GT7-384 (SHADGT_DRAW_REPEAT=0 off): the recorder's job (its number) and whether its
    /// registers are the last draw job's but for user data. ~0: not in a draw job.
    static bool RepeatsDraws();
    static bool ChecksRepeats();
    static bool RepeatsLetters(); ///< PERF-GT7-879
    static bool RepeatsHulls();
    /// FIX-GT7-763 (recorder's thread): called once the command thread has done all that is recorded so far
    /// and the card the compute lists among it (FIX-GT7-764).
    void AfterReplay(void (*call)(u64), u64 number);
    void SetDrawRepeats(bool same_registers, u64 job) {
        Rec().same_registers = same_registers;
        Rec().job = job;
    }
    void SetSelectedPipeline(SelectedPipeline* selected) {
        Rec().selected_pipeline = selected;
    }
    /// PERF-056: a used selection goes back for reuse with its vectors' capacity.
    void RecycleSelectedPipeline(SelectedPipelinePtr selected) {
        if (selected) {
            selected->keepalive = {};
        }
        selected_recycler.Give(std::move(selected));
    }

    void Draw(bool is_indexed, u32 index_offset = 0, bool world_hud = false);
#ifdef RYTY_GPU
    /// PERF-GT7-837: an indexed draw the command thread knows for the other eye's of the one before, into that
    /// one's command; false: nothing was done, Draw it is.
    bool JoinNext(u32 index_offset);
#endif
    void DrawIndirect(bool is_indexed, VAddr arg_address, u32 offset, u32 size, u32 max_count,
                      VAddr count_address, u16 vertex_sgpr_offset, u16 instance_sgpr_offset);

    void DispatchDirect();
    void DispatchIndirect(VAddr address, u32 offset, u32 size);

    void ScopeMarker(fmt::string_view fmt, fmt::format_args args, auto&& func) {
        if (host_markers_enabled) {
            ScopeMarkerBegin(fmt::vformat(fmt, args));
            func();
            ScopeMarkerEnd();
        } else {
            func();
        }
    }

    void ScopeMarkerBegin(const std::string_view& str, bool from_guest = false);
    void ScopeMarkerEnd(bool from_guest = false);
    void ScopedMarkerInsert(const std::string_view& str, bool from_guest = false);
    void ScopedMarkerInsertColor(const std::string_view& str, const u32 color,
                                 bool from_guest = false);

    void FillBuffer(VAddr address, u32 num_bytes, u32 value, bool is_gds);
    void CopyBuffer(VAddr dst, VAddr src, u32 num_bytes, bool dst_gds, bool src_gds);
    u32 ReadDataFromGds(u32 gsd_offset);
    /// exact_write_size: bytes a faulting CPU store writes from addr, when known (PERF-011b).
    bool InvalidateMemory(VAddr addr, u64 size, bool assume_locks = false,
                          u64 exact_write_size = 0);
    void OnCpuStack(VAddr addr, u64 size);
    bool ReadMemory(VAddr addr, u64 size, bool assume_locks = false);
    /// FIX-079: see BufferCache::CanWriteThrough; never over images.
    bool CanWriteThrough(VAddr addr, u64 size);
    /// PERF-106: whether CPU writes can ever go through to tracked pages (FIX-079): never in
    /// native mode, which watches every write.
    bool WritesThrough() const {
#ifdef RYTY_GPU
        return native == nullptr;
#else
        return true;
#endif
    }
    void FinishWriteThrough(VAddr page, std::span<const u8> before, VAddr store, u64 store_size);
    bool IsMapped(VAddr addr, u64 size);
    void MapMemory(VAddr addr, u64 size);
    void RegisterMemory(VAddr addr, u64 size);
    void UnmapMemory(VAddr addr, u64 size);
    /// FIX-GT7-077: Ryty mapped guest memory (call before MapMemory): GPU copies of what was mapped
    /// there before go.
    void OnNewMapping(VAddr addr, u64 size);

    u64 Flush();
    void Finish();
    void OnSubmit();
    /// DIAG-051: runs func once the GPU has finished everything recorded so far.
    void WhenGpuDone(Common::UniqueFunction<void>&& func);
    [[nodiscard]] bool HasPendingAsyncReadbacks() const {
        return buffer_cache.HasPendingAsyncReadbacks();
    }
    /// DIAG-016: where a synchronous GPU drain came from.
    enum class DrainSource : u32 {
        Submit,
        GfxEos,
        GfxEop,
        GfxWriteData,
        AscWriteData,
        AscReleaseMem,
        GdsStore,
        Count,
    };
    void OnFence(DrainSource source);
    void FinishForGds();
    /// Defers a graphics fence signal until the GPU completes when readbacks are pending or
    /// another fence is already deferred. Returns false if the caller should signal now.
    /// value: the bytes the fence will write, when known when it is processed (PERF-014).
    bool DeferFenceSignal(VAddr address, Common::UniqueFunction<void>&& signal,
                          bool compute_queue = false, std::span<const u8> value = {},
                          bool flush = true);
    /// D5: submits fences deferred without a submit of their own (recorder out of work).
    void FlushDeferredFences();
    /// PERF-GT7-008: the recorder ran out of work (the native renderer begins its next list).
    void OnRecorderIdle();
    /// D6: the imported guest memory holding a range read in place, when direct mode can.
    std::optional<std::pair<const VideoCore::Buffer*, u64>> DirectReadBuffer(VAddr address,
                                                                             u64 size);
    /// FIX-019: a WRITE_DATA packet whose guest write was deferred also writes the GPU copy of
    /// the memory now, in command order, as hardware does.
    void InlineDeferredWrite(VAddr address, std::span<const u8> data);
    std::atomic<bool> deferred_unflushed{false}; // D5
    /// PERF-014: the dword at address once all deferred fence writes that cover it land.
    std::optional<u32> PendingFenceDword(VAddr address);
    /// PERF-SGT-496: a wait of this one of the game's queues (0: the draws', else vqid + 1) was ended by a fence that has not
    /// gone out yet. The one Vulkan queue ran what follows after the fenced work; with jobs on the card's second queue the
    /// main queue has to wait for them.
    void TookPendingFence(VAddr address, u32 guest_queue);
    [[nodiscard]] bool HasReadbackFences() const {
        return readback_fences.load() != 0;
    }
    /// Submits recorded GPU work if deferred fences are outstanding (before blocking waits).
    void FlushForDeferredFences();
    /// FEAT-GT7-300 (recorder): a guest compute submission ends: its part on the compute queue goes.
    void SubmitAsyncCompute();
    /// FEAT-GT7-300 (recorder): the guest queue whose job runs passed a wait for this label.
    void NoteAsyncWait(VAddr address);
    void SubmitChunkIfNeeded();
    void RecordDeferredFenceLatency(std::chrono::steady_clock::time_point deferred_at);

    PipelineCache& GetPipelineCache() {
        return pipeline_cache;
    }

    template <typename Func>
    void ForEachMappedRangeInRange(VAddr addr, u64 size, Func&& func) {
        const auto range = decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
        Common::RecursiveSharedLock lock{mapped_ranges_mutex};
        for (const auto& mapped_range : (mapped_ranges & range)) {
            func(mapped_range);
        }
    }

#ifdef RYTY_GPU
    /// NAT-100: native mode's renderer (SHADGT_NATIVE=1), or nullptr.
    NativeRenderer* Native() const noexcept {
        return native.get();
    }
    /// NAT-100: WRITE_DATA written on the GPU in command order (native mode); false when it
    /// can't be (the caller writes it as before).
    bool NativeInlineWrite(VAddr address, std::span<const u8> data);
#endif
    /// NAT-116 (SHADGT_FRAME_DUMP_AT=<seconds>): at a flip after that time, every render target
    /// the next frame draws into is saved to user\log\dump-<old|native>-<seconds>\ at the flip
    /// after it (raw texels; tools: dump2png.py). Called by the presenter at each flip.
    void FrameDumpFlip();
    /// FIX-156 (diagnosis): starts collecting the frame dump now (finished at the next flip).
    void StartFrameDumpNow();
    /// NAT-116: whether the frame being drawn is dumped (render targets are noted).
    bool FrameDumpCollecting() const noexcept {
        return frame_dump_collecting;
    }
    /// NAT-130 (SHADGT_TRACE_RANGE=<hex lo>-<hex hi>): passes, dispatches, copies and fills that
    /// touch guest memory in [lo, hi) are logged all run long (NAT-130 lines), as the frame dump's
    /// events. The hooks run when this or the dump wants them.
    static std::pair<VAddr, VAddr> TraceRange();
    /// PERF-SGT-368: whether SHADGT_TRACE_RANGE is set at all, a load and a branch where it is
    /// asked. TraceRange is a call and a thread-safe static, and Traced asked it at each texture
    /// a draw binds: TraceRange and RefreshSources around it (inlined in Release) were 1.3 % of
    /// the recorder thread in a GT7 replay.
    static bool TraceRangeSet() noexcept {
#ifdef SHADGT_DIAGNOSTICS
        return g_trace_range.On();
#else
        return false; // TraceRange is empty: Common::DiagEnv reads no switch in Release
#endif
    }
#ifndef NDEBUG
    bool FrameDumpActive() const noexcept {
        return frame_dump_collecting ||
               (TraceRangeSet() && TraceRange().first != TraceRange().second);
    }
#elif defined(SHADGT_DIAGNOSTICS)
    // F1/F8 captures in an optimized diagnostics build: only the dump, no trace range.
    bool FrameDumpActive() const noexcept { return frame_dump_collecting; }
#else
    // Release (PERF-SGT-025): no capture, so the per-draw checks are dropped at compile time.
    constexpr bool FrameDumpActive() const noexcept { return false; }
#endif
    /// NAT-130: whether [address, address + size) meets the traced range.
    static bool Traced(VAddr address, u64 size) {
        if (!TraceRangeSet()) {
            return false;
        }
        const auto [lo, hi] = TraceRange();
        return lo != hi && ((address < hi && address + std::max<u64>(size, 1) > lo) ||
                            TracedElsewhere(address, size));
    }
    /// DIAG-168: more ranges after the first, separated by commas.
    static bool TracedElsewhere(VAddr address, u64 size);
    /// NAT-117: the dumped frame's work in GPU order (passes with the targets the registers name
    /// and whether they start cleared, fills, metadata clears), written as events.txt next to
    /// the dump. Consecutive draws into the same targets are one line.
    void FrameDumpPass(const AmdGpu::Regs& regs, const RenderState& state,
                       const GraphicsPipeline* pipeline);
    void FrameDumpEvent(std::string text);
    /// NAT-123: the name a sampled texture is dumped under (its T#: address, size, mips,
    /// layers, format), the same in both renderers.
    static std::string FrameDumpTextureKey(const VideoCore::ImageInfo& info);
    /// NAT-118: a dispatch of the dumped frame with what it writes (buffers, storage images).
    void FrameDumpDispatch(const Shader::Info& cs, const AmdGpu::ComputeProgram& program,
                           bool indirect);

    std::thread::id GetGpuCommandProcessorThread();
    /// The command processor thread or the draw pipe's recorder thread (PERF-031).
    bool IsGpuThread() const;
    void OnGpuThreadFault();
    bool CommandThreadFaultIsUrgent();
#ifdef __linux__
    bool IsGpuThreadTid(u32 tid) const;
#endif
#ifdef __linux__
    u32 GetGpuCommandProcessorThreadId();
#endif

private:
    friend class NativeRenderer;
    /// NAT-101: the dynamic state the Update*State functions fill: the scheduler's, or a native
    /// command list's while native mode records into it.
    static inline thread_local DynamicState* t_dynamic_state = nullptr;
    DynamicState& DynState() const {
        return t_dynamic_state ? *t_dynamic_state : scheduler.GetDynamicState();
    }

    void PrepareRenderState(const GraphicsPipeline* pipeline);
    RenderState BeginRendering(const GraphicsPipeline* pipeline);
    void Resolve();
    void DepthStencilCopy(bool is_depth, bool is_stencil);
    void EliminateFastClear();

    void UpdateDynamicState(const GraphicsPipeline* pipeline, bool is_indexed,
                            bool quad_triangles = false) const;
    /// FEAT-SGT-088: all of these for a draw, but for the parts whose registers are as they were
    /// when DynState() was last made from them.
    void UpdateChangedState(const GraphicsPipeline* pipeline, bool is_indexed,
                            bool quad_triangles) const;
    void UpdateViewportScissorState() const;
    void UpdateDepthStencilState() const;
    void UpdatePrimitiveState(bool is_indexed, bool quad_triangles) const;
    void UpdateRasterizationState(const GraphicsPipeline* pipeline) const;
    /// NEO-GTS-508: the draw's sample positions for this pipeline (none without the state).
    /// NEO-GTS-511: `why` says why it gave the standard positions.
    SampleLocations::Pattern SampleLocationPattern(const GraphicsPipeline* pipeline,
                                                   SampleLocations::Why* why = nullptr) const;
    void UpdateColorBlendingState(const GraphicsPipeline* pipeline) const;

    bool FilterDraw();

    void BindBuffers(const Shader::Info& stage, Shader::Backend::Bindings& binding,
                     Shader::PushData& push_data);
    void BindTextures(const Shader::Info& stage, Shader::Backend::Bindings& binding);
    void LogInvalidTextureContext(const Shader::Info& stage, u32 sharp_offset);
    /// Copies flattened constants whose guest source is GPU-modified from the buffer cache into
    /// the uploaded flat buffer, so the shader sees them in GPU execution order.
    void RefreshGpuWrittenConstants(const Shader::Info& stage, const VideoCore::Buffer& flat_buffer,
                                    u64 flat_offset);
    /// FIX-SGT-115: calls run(begin, end, address) for each run of flattened words that
    /// RefreshGpuWrittenConstants copies again, until run returns true; true then.
    template <typename Run>
    bool ForEachGpuWrittenRun(std::span<const u64> sources, Run&& run);
    /// FIX-SGT-115 (Shader::g_flat_sources_probe): whether RefreshGpuWrittenConstants would
    /// replace any of the words read from these sources.
    static bool FlatSourcesMayChange(const void* rasterizer, std::span<const u64> sources);
    void RebindTextures(bool is_compute, u32 num_color_targets);
    void FinalizeTextureLayouts(RenderState* render_state = nullptr);
    bool BindResources(const Pipeline* pipeline);

    void BindVertexBuffers(const GraphicsPipeline* pipeline);
    void BindIndexBuffer(u32 index_offset = 0);
    bool CanDrawQuadListAsTriangles(bool is_indexed, u32 index_offset);
    u32 BindQuadListIndices(bool is_indexed, u32 index_offset);

    void ResetBindings(bool is_compute);

    bool IsComputeMetaClear(const Pipeline* pipeline);
    bool IsComputeImageCopy(const Pipeline* pipeline);
    bool IsComputeImageClear(const Pipeline* pipeline);

private:
    friend class VideoCore::BufferCache;

    const Instance& instance;
    Scheduler& scheduler;
    Runtime& runtime;
    VideoCore::PageManager page_manager;
    VideoCore::BufferCache buffer_cache;
    VideoCore::TextureCache texture_cache;
    AmdGpu::Liverpool* liverpool;
    Core::MemoryManager* memory;
    boost::icl::interval_set<VAddr> mapped_ranges;
    Common::SharedFirstMutex mapped_ranges_mutex;
    PipelineCache pipeline_cache;
    const bool host_markers_enabled;
    const bool guest_markers_enabled;

    struct ImageBinding {
        VideoCore::ImageId image_id;
        VideoCore::TextureCache::ImageDesc desc;
    };
    // PERF-042: decoded texture descriptors. A T# and the resource's depth/written/array flags
    // decide the image description completely (ImageInfo, ImageViewInfo), so a T# that passed
    // the checks before is not checked and decoded again. Direct-mapped, by hash.
    struct DecodedTsharp {
        std::array<u32, 8> sharp{};
        u8 flags{};
        bool valid{};
        VideoCore::TextureCache::ImageDesc desc;
        VideoCore::TextureCache::FindMemo find_memo; // PERF-114
    };

    // PERF-047: the recorder thread binds a graphics draw through its own copies of the pipeline
    // cache's infos, which the command thread keeps reusing for its lookups.
    struct ShadowInfo {
        std::unique_ptr<Shader::Info> info;
        u64 identity{};
        u8 num_buffers{}, num_images{}, num_samplers{}; ///< PERF-GT7-721: of info, to fetch its lists by
        std::array<u32, Shader::NUM_USER_DATA_REGS> user_data{};
        u64 run{}; ///< FEAT-SGT-094: SelectedStage::run of what was put in last
    };
    /// FEAT-SGT-022 step 2: what one recorder thread installs and reads for the draw it records.
    /// Its own shadow infos, so two recorders binding the same shader never write one copy.
    struct RecorderStages {
        std::unordered_map<const Shader::Info*, ShadowInfo> shadow_infos;
        // PERF-065: the last shadow found for a canonical info, direct-mapped by its address.
        std::array<std::pair<const Shader::Info*, ShadowInfo*>, 512> shadow_lookup{};
        SelectedPipeline* selected_pipeline{}; ///< PERF-047
        BufferPlan* buffer_plan{};             ///< PERF-067
        bool same_registers{};                 ///< PERF-GT7-384
        u64 job = ~u64{0};
        u64 pixel_run{}; ///< FEAT-SGT-094: SelectedStage::run of the draw's pixel stage
        /// PERF-SGT-490, 491: of the stages installed last, by SwStage, and the draw's vertex V#s (none: read here).
        std::array<StageContents, Shader::MaxStageTypes> contents{};
        const SelectedVertices* vertices{};
    };
    RecorderStages main_recorder_stages;
    RecorderStages& Rec() {
        return main_recorder_stages;
    }
    const RecorderStages& Rec() const {
        return main_recorder_stages;
    }
    // FIX-077 (under the lookup lock): the identity each cache info was last seeded with.
    tsl::robin_map<const Shader::Info*, u64, Common::PointerHash> seeded_infos; ///< PERF-SGT-026
    struct {
        u64 ahead;
        u64 compute_ahead; // PERF-055
        u64 mismatched;
        u64 recorder;
        u64 verified;
        u64 verify_failed;
        std::chrono::steady_clock::time_point since;
    } select_stats{};
    u64 select_verify_count{};
    std::atomic<u32> shared_lookup_turn{};  ///< PERF-415
    std::atomic<u32> shared_lookup_draws{}; ///< PERF-415: not yet counted by the cache
    Common::Recycler<SelectedPipelinePtr, 4096> selected_recycler;
    struct SeenTable; ///< FEAT-SGT-080 (vk_rasterizer_seen.cpp)
    SeenTable* seen_table{};
    SeenTable& MadeSeenTable();
    void TakeSeenCapture(SeenCapture& capture);
    void SeenTick(SeenTable& t);
public:
    /// FEAT-SGT-094 (command thread): the next pixel stage selected is not the last one's, whatever it
    /// reads: guest memory may have been written since without a job of the recorder's.
    void ForgetPixelRun();
private:
    void SeenWindow(SeenTable& t, bool force_line);
    const Common::ReadCapture* read_capture{}; // PERF-063
    const char* capture_failure{};
    std::vector<std::pair<VAddr, u64>> capture_writes; // PERF-070
    std::atomic<u64> guards_dropped{};
    /// MT-007 (buffer stage thread): ranges the planned jobs not recorded yet write. A later
    /// job's read over one is left to the recorder, so the stage does not wait after them.
    struct PendingWrite {
        u64 seq;
        VAddr begin;
        VAddr end;
    };
    std::deque<PendingWrite> pending_writes;
    std::mutex pending_writes_mutex; // R5: the dispatcher adds, the workers read
    u64 stage_seq{};
    std::atomic<u64> recorded_seq{};
    std::array<std::atomic<u64>, 4> plan_refusals{};
    std::optional<std::pair<const VideoCore::Buffer*, u64>> TakePlannedBuffer(VAddr address,
                                                                               u32 size,
                                                                               bool written,
                                                                               bool texel);
    struct {
        u64 used;
        u64 redone;
        u64 mismatched;
        std::chrono::steady_clock::time_point since;
    } plan_stats{};
    struct CaptureScan {
        // Ranges already scanned for the current capture (they repeat across draws).
        u64 capture_id{};
        std::unordered_set<u64> ranges;
        u64 pages_checked{};
    } capture_scan; // PERF-056
    /// The pipeline of a graphics draw: the one selected ahead when it still fits the memory the
    /// recorder sees, else looked up here. With PERF-047 the draw's infos are the copies.
    const GraphicsPipeline* AcquireGraphicsPipeline(const DrawIndirectParams& params,
                                                    bool selected_allowed,
                                                    std::shared_ptr<const void>* owner = nullptr);
    /// FIX-198: as AcquireGraphicsPipeline selecting here, but a pipeline (and its shaders)
    /// still building is waited for instead of the draw being skipped.
    /// FIX-GT7-109: with a deadline, null when the draw's shaders or pipeline weren't ready by
    /// then (the draw is skipped; they keep building on the workers).
    const GraphicsPipeline* AcquireGraphicsPipelineWaiting(
        const DrawIndirectParams& params,
        std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max(),
        std::shared_ptr<const void>* owner = nullptr);
    /// Points the pipeline's stages at copies holding the given user data; with `validate`,
    /// false if a stage's flattened user data now differs from what selection used.
    /// PERF-065: the selection's flattened user data is moved into the stage (swapped).
    /// PERF-GT7-721: `fetch_lists` asks for the stages' descriptor lists, for a draw that binds them all.
    /// present: SelectedPipeline's, when `stages` are its own.
    bool InstallDrawStages(const Pipeline* pipeline,
                           std::array<SelectedStage, Shader::MaxStageTypes>& stages,
                           bool validate, u32 present = SelectedPipeline::AllStages,
                           bool fetch_lists = false);
    ShadowInfo& ShadowOf(const Shader::Info* canonical, const Shader::Info* seed);
    /// The user data of the infos the pipeline cache just selected (under its lock).
    /// PERF-055: the compute stage of the pipeline just looked up, in its pipeline slot.
    void CopyComputeStage(std::array<SelectedStage, Shader::MaxStageTypes>& out);
    /// PERF-055: the dispatch's compute pipeline, as selected ahead or looked up here.
    const ComputePipeline* AcquireComputePipeline();
    void CopySelectedStages(std::array<SelectedStage, Shader::MaxStageTypes>& out);
    /// PERF-415: an already built pipeline for the draw, looked up under the shared lookup lock
    /// as game job threads do (NAT-031), with its stages installed; nullptr when the full,
    /// exclusive lookup must run instead.
    const GraphicsPipeline* AcquireBuiltPipelineShared(const DrawIndirectParams& params,
                                                       std::shared_ptr<const void>* owner);
    /// PERF-415: under the exclusive lookup lock, before a full lookup.
    void CountSharedLookups();
    void SeedStage(SelectedStage& selected, const Shader::Info* info);
    // FIX-046: bumped on every unmap (any thread); the decoded T#s are checked again after it.
    std::atomic<u64> tsharp_epoch{};
    /// FIX-046: whether the address is inside the guest address space.
    bool IsMappedStart(VAddr address);


    struct BoundTexture {
        u32 descriptor_index;
        VideoCore::ImageId image_id;
        VideoCore::TextureCache::ImageDesc* desc; // PERF-121: points into image_bindings
        vk::Image backing_image;
    };

    struct BoundBuffer {
        const VideoCore::Buffer* buffer;
        u64 offset;
        u32 size;
        bool is_written;
        VAddr guest_address{};
    };

    /// MT-001: the per-draw state of one recording thread. The recorder thread uses main_ctx;
    /// worker threads of the multithreaded recorder get their own.
    struct DrawContext {
        bool dlssNativeDraw{};
        u64 dlssNativeUid{};
        std::array<ImageBinding, Shader::NUM_IMAGES> image_bindings;
        u32 image_binding_base = 0; // PERF-121: next free entry across the draw's stages
        /// PERF-123: each hardware stage's last image bindings, reused when the next draw's
        /// stage reads the same T#s and no image was (un)registered since.
        struct StageImageMemo {
            const Shader::Info* stage{};
            u64 hash{};
            u64 generation{};
            u64 epoch{};
            bool valid{};
            std::vector<ImageBinding> bindings;
            std::vector<u32> array_sizes;
        };
        std::array<StageImageMemo, 8> stage_image_memos;
        std::vector<DecodedTsharp> decoded_tsharps;
        u64 decoded_epoch{};
        std::array<ImageBinding, AmdGpu::NUM_COLOR_BUFFERS> cb_descs;
        std::pair<VideoCore::ImageId, VideoCore::TextureCache::ImageDesc> db_desc;
        boost::container::static_vector<vk::DescriptorImageInfo, Shader::NUM_IMAGES> image_infos;
        boost::container::static_vector<vk::DescriptorBufferInfo, Shader::NUM_BUFFERS> buffer_infos;
        boost::container::static_vector<BoundTexture, Shader::NUM_IMAGES> bound_textures;
        boost::container::static_vector<BoundBuffer, Shader::NUM_BUFFERS> bound_buffers;
        boost::container::static_vector<VideoCore::ImageId, Shader::NUM_IMAGES> bound_images;
        std::string diag_empty_bindings;
        boost::container::static_vector<VideoCore::ImageId, Shader::NUM_IMAGES> diag_storage_images;
        u32 set_write_index{};
        Pipeline::DescriptorWrites set_writes;
        Pipeline::WriteSets set_write_sets; // SHD-002
        Shader::PushData push_data;
        vk::ImageAspectFlags attachment_feedback_loop{};
        bool needs_barrier{};
    };
    DrawContext main_ctx;
#ifdef RYTY_GPU
    GtsDlssPass temporalDlss;
    void applyTemporalDlss(const GraphicsPipeline* pipeline, const RenderState& state,
                           GtsSceneBinding* scene_binding = nullptr);
    void prepareNativeHud(RenderState& state);
#endif
    bool TemporalOwnsDisplay();
    DrawContext* ctx = &main_ctx;
    /// DIAG-041: buffers and images of the current draw that were bound empty.
    /// DIAG-044: records the current draw or dispatch in the dependency history.
    void RecordDiagHistory(const Pipeline* pipeline, bool compute, u32 count);
    /// DIAG-044: logs and dumps everything the image's current contents were made from.
    void TraceImageDependencies(VideoCore::ImageId image_id);
    VideoCore::ImageId diag_trace_source{};
    std::string diag_trace_tag{"thumb"};
    /// DIAG-045: images of the current draw or dispatch bound for writing (storage).


    u32 invalid_texture_context_count{};
    std::unordered_set<u64> logged_gpu_constant_shaders;
    std::atomic<u32> deferred_fences{};
    std::atomic<u64> background_readbacks{}; // FIX-070
    std::atomic<s64> last_readback_fence_ns{}; // PERF-063
    std::atomic<s64> last_native_fence_submit_ns{}; // per renderer, never shared across devices
    /// PERF-014b: deferred fences that will also bring GPU data back to guest memory.
    std::atomic<u32> readback_fences{};
    u32 draws_since_submit{};
    struct DrainStats {
        std::chrono::steady_clock::time_point window_start{};
        std::array<u32, u32(DrainSource::Count)> count{};
        std::array<u64, u32(DrainSource::Count)> total_us{};
    } drain_stats;
    void ProcessDownloadsTimed(DrainSource source);
    void RecordDrain(DrainSource source, std::chrono::steady_clock::time_point start);
    std::mutex deferred_fences_mutex;
    struct DeferredFenceStats {
        std::chrono::steady_clock::time_point window_start{};
        u64 window_frame{};
        u64 count{};
        u64 total_us{};
        u64 max_us{};
    } deferred_fence_stats;
    tsl::robin_map<VAddr, u32, Common::AddressHash> deferred_fence_addresses; // PERF-GT7-721: and those below
    std::unordered_map<VAddr, std::vector<u8>> pending_fence_bytes;
    // FEAT-GT7-300, guarded by deferred_fences_mutex: labels the graphics work still writes (how
    // many times, its last value), and the last compute fence of a label.
    tsl::robin_map<VAddr, std::pair<u32, u64>, Common::AddressHash> graphics_fence_ticks;
    tsl::robin_map<VAddr, u64, Common::AddressHash> async_fence_numbers;
    std::array<std::atomic<u32>, 32> async_graphics_fences{}; ///< by guest queue
    /// PERF-GT7-400: fences that wait for graphics work, counted as they are deferred and as they ran (in that
    /// order); the last one of each queue and label, for a fence of the compute queue that comes after it.
    u64 graphics_fences_made{};
    std::atomic<u64> graphics_fences_ran{};
    std::array<u64, 32> last_graphics_fence{};
    /// PERF-SGT-500: and each queue's last one of the compute queue's (AsyncCompute::Defer), for one with the graphics.
    std::array<u64, 32> last_lane_fence{};
    u64 AfterLaneFences(bool compute_queue, u64 same_label) noexcept;
    void WatchGridOrder(bool compute_queue, Common::UniqueFunction<void>& signal) noexcept;
    tsl::robin_map<VAddr, u64, Common::AddressHash> last_label_fence;
    /// PERF-SGT-496: what a pending fence waits for on the second queue, and whose fence it is.
    struct FenceSide {
        u64 value;
        u32 guest_queue;
    };
    std::unordered_map<VAddr, FenceSide> pending_fence_side;
    Shader::FlatSourcesProbe flat_sources_probe{&FlatSourcesMayChange, this}; // FIX-SGT-115
    u64 gpu_constant_refresh_count{};
    u64 next_gpu_constant_refresh_report{1000};
#ifdef RYTY_GPU
    std::unique_ptr<NativeRenderer> native; // NAT-100
#endif
    // NAT-116
    bool frame_dump_collecting{};
    bool frame_dump_done{};
    bool frame_dump_write_old{}; // written at the next draw (not at the flip)
#if !defined(NDEBUG) || defined(SHADGT_DIAGNOSTICS)
    bool debug_frame_dump_active{};
    bool debug_frame_dump_previous_done{};
    std::filesystem::path debug_frame_dump_dir;
#endif
    std::filesystem::path frame_dump_dir;
    /// FIX-153 (diagnosis): render targets of the dumped frame the CPU reads back (from
    /// 0xf000000000 up), and how many flips to wait before their guest memory is saved.
    u32 frame_dump_index{}; ///< FIX-156 (diagnosis): which SHADGT_FRAME_DUMP_AT time is next
    std::vector<VAddr> frame_dump_mem;
    std::filesystem::path frame_dump_mem_dir;
    u32 frame_dump_mem_wait{};

public:
    /// FIX-153 (diagnosis, SHADGT_EXPOSURE_LOG=1): the auto exposure's inputs over time: the
    /// brightness grids the CPU reads back, and the exposure GT Sport's shaders get.
    static bool ExposureLogOn();
    void ExposureLogShader(const Shader::Info& stage, const char* renderer);

private:
    std::mutex exposure_mutex;
    std::vector<std::pair<VAddr, u64>> exposure_targets; // brightness grid, flip drawn at
    u64 exposure_flip{};
    std::array<u32, 2> exposure_last{};
    std::atomic<bool> exposure_dump_requested{false};
    std::vector<std::pair<VideoCore::ImageId, u64>> frame_dump_old; // image, uid
    void FrameDumpNoteOld();
    void FrameDumpWriteOld();
    std::mutex frame_dump_mutex; // NAT-117
    struct FrameDumpEntry {
        std::string key;    ///< what merges consecutive draws (targets, clears)
        std::string detail; ///< the pass's first draw (NAT-118)
        u32 draws;
    };
    std::vector<FrameDumpEntry> frame_dump_events;
    std::string trace_last_pass; // NAT-130
    void TraceText(const std::string& text);
    void FrameDumpWriteEvents(const std::filesystem::path& dir);
    /// NAT-123: GPU-written images the frame sampled, by texture key (old path).
    std::vector<std::tuple<std::string, VideoCore::ImageId, u64>> frame_dump_textures;
};

} // namespace Vulkan
