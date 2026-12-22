// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <optional>
#include <string>

#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <deque>
#include <map>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <semaphore>
#include <span>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <tsl/robin_set.h>
#include "common/fast_hash.h"
#include <vector>
#include <queue>

#include "common/assert.h"
#include "common/slot_vector.h"
#include "common/types.h"
#include "common/recycling_pool.h"
#include "common/unique_function.h"
#include "video_core/amdgpu/cb_db_extent.h"
#include "video_core/amdgpu/read_ahead_states.h"
#include "common/read_capture.h"
#include "video_core/amdgpu/regs.h"
#include "video_core/amdgpu/regs_delta.h"
#include "video_core/amdgpu/regs_versions.h"

namespace Vulkan {
class Rasterizer;
}

namespace Libraries::VideoOut {
struct VideoOutPort;
}

namespace AmdGpu {

class DrawPipe;
struct PM4CmdWaitRegMem;

struct Liverpool {
    static constexpr u32 GfxQueueId = 0u;
    static constexpr u32 NumGfxRings = 1u;     // actually 2, but HP is reserved by system software
    static constexpr u32 NumComputePipes = 7u; // actually 8, but #7 is reserved by system software
    static constexpr u32 NumQueuesPerPipe = 8u;
    static constexpr u32 NumComputeRings = NumComputePipes * NumQueuesPerPipe;
    static constexpr u32 NumTotalQueues = NumGfxRings + NumComputeRings;
    static_assert(NumTotalQueues < 64u); // need to fit into u64 bitmap for ffs

    enum ContextRegs : u32 {
        DbZInfo = 0xA010,
        CbColor0Base = 0xA318,
        CbColor1Base = 0xA327,
        CbColor2Base = 0xA336,
        CbColor3Base = 0xA345,
        CbColor4Base = 0xA354,
        CbColor5Base = 0xA363,
        CbColor6Base = 0xA372,
        CbColor7Base = 0xA381,
        CbColor0Cmask = 0xA31F,
        CbColor1Cmask = 0xA32E,
        CbColor2Cmask = 0xA33D,
        CbColor3Cmask = 0xA34C,
        CbColor4Cmask = 0xA35B,
        CbColor5Cmask = 0xA36A,
        CbColor6Cmask = 0xA379,
        CbColor7Cmask = 0xA388,
    };

    Regs regs{};
    std::array<CbDbExtent, NUM_COLOR_BUFFERS> last_cb_extent{};
    CbDbExtent last_db_extent{};

public:
    explicit Liverpool();
    ~Liverpool();

    void SubmitGfx(std::span<const u32> dcb, std::span<const u32> ccb);
    void SubmitAsc(u32 gnm_vqid, std::span<const u32> acb);

    void SubmitDone() noexcept {
        std::scoped_lock lk{submit_mutex};
        mapped_queues[GfxQueueId].ccb_buffer_offset = 0;
        mapped_queues[GfxQueueId].dcb_buffer_offset = 0;
        submit_done = true;
        submit_cv.notify_one();
    }

    void WaitGpuIdle() noexcept {
        std::unique_lock lk{submit_mutex};
        submit_cv.wait(lk, [this] { return num_submits == 0; });
    }

    /// PERF-031: the registers the draw pipe's recorder thread works with.
    struct RecorderState {
        Regs regs{};
        ComputeProgram cs{};
        std::array<CbDbExtent, NUM_COLOR_BUFFERS> cb_extent{};
        CbDbExtent db_extent{};
        RegVersions versions{}; ///< FEAT-SGT-088: of regs and the extents (a pipe's recorder only)

        RecorderState() = default;
        /// FEAT-SGT-079: a further recorder's own copy. Its versions are numbers of its own, so no
        /// two recorders' versions are ever equal for different registers.
        RecorderState(const RecorderState& other)
            : regs{other.regs}, cs{other.cs}, cb_extent{other.cb_extent}, db_extent{other.db_extent} {
            versions.last = RegVersions::NewSpace();
        }
        RecorderState& operator=(const RecorderState&) = delete;
        /// A job's changes to the registers and the extents, the versions moved for what changed.
        void BringUpToDate(std::span<const u32> delta,
                           const std::array<CbDbExtent, NUM_COLOR_BUFFERS>& cb,
                           const CbDbExtent& db);
    };
    /// NAT-030: the calling thread's own draw registers (a native render job's, read from the
    /// job's commands), or nullptr for the live ones. DrawRegs() and the extents follow it.
    static void SetThreadDrawState(RecorderState* state) {
        recorder_state = state;
    }

    /// FEAT-SGT-079 (SHADGT_RECORDER_B_REGS): the recorder thread reads the second copy of the
    /// draw registers while it records into the second record context, the first otherwise.
    /// Both are brought up to date by every job. Nothing on other threads or without the copy.
    /// FEAT-SGT-079 (free50): by the record context's index (0 the first). Two copies exist today (the tag
    /// carries one owner bit): every index past 0 reads the second. A third recorder needs a copy per owner.
    void SelectRecorderCopy(u32 context) {
        // With a second recorder thread each thread reads its own copy, whatever the context.
        if (recorder_b && !second_recorder &&
            (recorder_state == recorder.get() || recorder_state == recorder_b.get())) {
            recorder_state = context != 0 ? recorder_b.get() : recorder.get();
        }
    }

    /// PERF-031: the registers of the draw or dispatch being recorded. On the recorder thread
    /// of the draw pipe these are its copy, up to date with that draw; otherwise the live ones.
    const Regs& DrawRegs() const {
        return recorder_state ? recorder_state->regs : regs;
    }
    const ComputeProgram& DrawCsRegs() {
        return recorder_state ? recorder_state->cs : GetCsRegs();
    }
    const CbDbExtent& DrawCbExtent(u32 cb) const {
        return recorder_state ? recorder_state->cb_extent[cb] : last_cb_extent[cb];
    }
    const CbDbExtent& DrawDbExtent() const {
        return recorder_state ? recorder_state->db_extent : last_db_extent;
    }
    /// FEAT-SGT-088: the versions of DrawRegs() and the extents, or null where none are kept.
    const RegVersions* DrawRegVersions() const {
        return recorder_state && recorder_state->versions.Known() ? &recorder_state->versions
                                                                  : nullptr;
    }

    /// PERF-031: whether draws are recorded on a second thread (SHADGT_DRAW_PIPE=1).
    bool Pipelined() const {
        return pipelined.load(std::memory_order_acquire);
    }
    /// The command processor thread, or the draw pipe's recorder thread.
    bool IsGpuThread(std::thread::id id) const;
#ifdef __linux__
    bool IsGpuThreadTid(u32 tid) const;
#endif
    /// A fault on the command processor thread: its handling uses the caches, so the recorder
    /// finishes first.
    void OnGpuThreadFault();

    bool IsGpuIdle() const {
        return num_submits == 0;
    }

    void SetVoPort(Libraries::VideoOut::VideoOutPort* port) {
        vo_port = port;
    }

    /// NAT-030: for the native renderer's job threads.
    Vulkan::Rasterizer* GetRasterizer() const {
        return rasterizer;
    }

    void BindRasterizer(Vulkan::Rasterizer* rasterizer_) {
        {
            std::scoped_lock lk{submit_mutex};
            rasterizer = rasterizer_;
        }
        // FIX-SGT-134: the command thread, started before the rasterizer, may already wait for
        // work; the splash precompile runs in its idle loop and the gated game submits nothing.
        submit_cv.notify_all();
    }

    /// PERF-050: a CPU fault's flush from a game thread; returns once it ran. With the draw pipe
    /// it runs as soon as the caches are free instead of behind all decoded work
    /// (-DisablePerf 62 queues it like any command). DIAG-050 times the wait.
    void SendFaultCommand(Common::UniqueFunction<void>&& func);
    /// FIX-079: queues fault work for the recorder ahead of its queued draws, without waiting;
    /// false (nothing queued) without the draw pipe's urgent queue.
    bool SendFaultCommandAsync(Common::UniqueFunction<void>&& func);
    bool CanSendFaultCommandAsync() const;

    /// PERF-054: a fault on the command thread is flushed like a game thread's (urgent work on
    /// the recorder) instead of draining every decoded job first, unless the command thread owns
    /// the caches already. -DisablePerf 65 drains.
    bool CommandThreadFaultIsUrgent();

    /// FEAT-SGT-079 (free18): frame_end: the command is a flip (it ends the frame for the frame book).
    template <bool wait_done = false, bool frame_end = false>
    void SendCommand(auto&& func) {
        if constexpr (wait_done) {
            std::binary_semaphore sem{0};
            {
                std::scoped_lock lk{submit_mutex};
                command_queue.emplace([&sem, &func] {
                    func();
                    sem.release();
                });
                command_frame_end.push(frame_end);
                ++num_commands;
                submit_cv.notify_one();
            }
            sem.acquire();
        } else {
            std::scoped_lock lk{submit_mutex};
            command_queue.emplace(std::move(func));
            command_frame_end.push(frame_end);
            ++num_commands;
            submit_cv.notify_one();
        }
    }

    void ReserveCopyBufferSpace() {
        GpuQueue& gfx_queue = mapped_queues[GfxQueueId];
        std::scoped_lock lk(gfx_queue.m_access);
        constexpr size_t GfxReservedSize = 2_MB >> 2;
        gfx_queue.ccb_buffer.reserve(GfxReservedSize);
        gfx_queue.dcb_buffer.reserve(GfxReservedSize);
    }

    /// Diagnostic (DIAG-009): most recent CE constant dump covering a range, if any.
    struct ConstDumpRecord {
        VAddr address{};
        u32 size{};
        u32 ce_count{};
        u32 de_count{};
        u64 sequence{};
    };
    std::optional<ConstDumpRecord> FindRecentConstDump(VAddr address, u64 size) const {
        std::optional<ConstDumpRecord> found;
        for (const auto& dump : recent_const_dumps) {
            if (dump.size != 0 && address >= dump.address &&
                address + size <= dump.address + dump.size &&
                (!found || dump.sequence > found->sequence)) {
                found = dump;
            }
        }
        return found;
    }
    u64 ConstDumpSequence() const {
        return const_dump_sequence;
    }
    /// Diagnostic (DIAG-010): most recent graphics command buffer covering a range.
    std::optional<ConstDumpRecord> FindRecentCmdBuffer(VAddr address, u64 size) const {
        std::optional<ConstDumpRecord> found;
        for (const auto& range : recent_cmd_buffers) {
            if (range.size != 0 && address >= range.address &&
                address + size <= range.address + range.size &&
                (!found || range.sequence > found->sequence)) {
                found = range;
            }
        }
        return found;
    }
    /// DIAG-053: a recent graphics command buffer overlapping a range (racy; diagnostics only).
    std::optional<ConstDumpRecord> OverlappingRecentCmdBuffer(VAddr address, u64 size) const {
        std::optional<ConstDumpRecord> found;
        for (const auto& range : recent_cmd_buffers) {
            if (range.size != 0 && address < range.address + range.size &&
                range.address < address + size && (!found || range.sequence > found->sequence)) {
                found = range;
            }
        }
        return found;
    }
    u64 CmdBufferSequence() const {
        return cmd_buffer_sequence;
    }
    void RecordCmdBuffer(const void* data, u64 size_bytes, bool indirect) {
        recent_cmd_buffers[cmd_buffer_sequence % recent_cmd_buffers.size()] = {
            .address = reinterpret_cast<VAddr>(data),
            .size = static_cast<u32>(size_bytes),
            .ce_count = indirect,
            .sequence = ++cmd_buffer_sequence,
        };
    }
    /// DIAG-061: tessellation constants as they were when the game submitted the draw using them
    /// (SHADGT_TESS_SUBMIT_CHECK=1).
    struct TessSubmitRecord {
        u64 submit{};
        s64 time_ns{};
        u32 ls_stride{};
        bool sane{};
        bool in_cmd_buffer{};
    };
    static std::optional<TessSubmitRecord> FindTessSubmit(VAddr base);
    /// PERF-082: label writes the buffer stage runs past. The stage notes how far the recorder
    /// was when it planned a draw; the recorder redoes a planned buffer a label written since
    /// lies in.
    u64 LabelsPushed() const {
        return labels_pushed.load(std::memory_order_acquire);
    }
    u64 LabelsDone() const {
        return labels_done.load(std::memory_order_acquire);
    }
    /// Whether a label pushed after `done` and up to `pushed` overlaps the range.
    bool LabelWrittenOver(u64 done, u64 pushed, VAddr address, u64 size) const;
    /// DIAG-062: the indirect buffer decoded last differed from its contents at submission.
    static bool CurrentIbChangedSinceSubmit();
    /// DIAG-066: how many EOPs were signaled, and which submission the last one ended.
    static std::string DescribeEops();
    /// DIAG-063: the indirect buffer the decoder is in (diagnostics only).
    static std::pair<const u32*, u32> CurrentDecodeIb();
    static void SetCurrentDecodeIb(const u32* data, u32 dwords);
    /// DIAG-061: submissions handed over, and the one being decoded now.
    u64 SubmittedCount() const {
        return submitted_count.load(std::memory_order_relaxed);
    }
    u64 DecodingSubmit() const {
        return decoding_submit.load(std::memory_order_relaxed);
    }
    std::pair<u32, u32> CeDeCounters() const {
        return {cblock.ce_count, cblock.de_count};
    }

    /// Diagnostic: submissions queued but not yet fully processed.
    u32 PendingSubmits() const {
        return num_submits;
    }

    inline ComputeProgram& GetCsRegs() {
        return mapped_queues[curr_qid].cs_state;
    }

    /// PERF-019: reads the graphics commands after the current packet without executing them,
    /// tracking register writes in a copy of the registers, and calls on_draw with that copy at
    /// each draw. on_draw returns true when it started a pipeline build. A later call for the
    /// same command buffer continues where the previous one stopped. Returns true when it
    /// stopped early (after `max_draws` new draws or `max_builds` builds).
    bool ScanAheadForPipelines(const std::function<bool(const Regs&)>& on_draw,
                               u32 max_draws = 2048, u32 max_builds = 48);

    /// PERF-034: upcoming draw states the command thread read ahead for the pipeline cache;
    /// null without the draw pipe.
    ReadAheadStates* PipeReadAheadStates() const {
        return read_ahead_states.get();
    }
    /// FIX-078: on the command thread with the draw pipe, reads the commands ahead now and
    /// queues the draw states found, so the shaders of the draws after one that needs new ones
    /// are translated while it waits for its own.
    void ReadAheadNow() {
        if (read_ahead_states && std::this_thread::get_id() == gpu_id) {
            PipeReadAhead();
        }
    }
    /// PERF-020: called on the command thread when a graphics command buffer starts, with the
    /// read-ahead positioned at its first packet.
    std::function<void()> on_command_buffer_start;

    struct AscQueueInfo {
        static constexpr size_t Pm4BufferSize = 1024;
        VAddr map_addr;
        u32* read_addr;
        u32 ring_size_dw;
        u32 pipe_id;
        std::array<u32, Pm4BufferSize> tmp_packet;
        u32 tmp_dwords;
    };
    Common::SlotVector<AscQueueInfo> asc_queues{64};

    std::thread::id GetGpuCommandProcessorThread() {
        return gpu_id;
    }

#ifdef __linux__
    u32 GetGpuCommandProcessorThreadId() {
        return gpu_tid;
    }
#endif

private:
    struct Task {
        struct promise_type {
            auto get_return_object() {
                Task task{};
                task.handle = std::coroutine_handle<promise_type>::from_promise(*this);
                return task;
            }
            static constexpr std::suspend_always initial_suspend() noexcept {
                // We want the task to be suspended at start
                return {};
            }
            static constexpr std::suspend_always final_suspend() noexcept {
                return {};
            }
            void unhandled_exception() {
                try {
                    std::rethrow_exception(std::current_exception());
                } catch (const std::exception& e) {
                    UNREACHABLE_MSG("Unhandled exception: {}", e.what());
                }
            }
            void return_void() {}
            struct empty {};
            std::suspend_always yield_value(empty&&) {
                return {};
            }
        };

        using Handle = std::coroutine_handle<promise_type>;
        Handle handle;
    };

    // PERF-019 read-ahead state: the commands after the packet being processed (and those of
    // the command buffers that called into it), and the scan position with its registers.
    std::span<const u32> lookahead_dcb{};
    std::vector<std::span<const u32>> lookahead_outer;
    std::unique_ptr<Regs> scan_regs;
    const u32* scan_buffer_end{};
    const u32* scan_resume{};
    bool scan_finished{};
    bool scan_blocked{}; // FIX-061: stopped at a REWIND the game has not published yet
    // PERF-022: draw packets and nested command buffers the read-ahead has already read in the
    // current submission; each is read once however often a read-ahead passes over it.
    tsl::robin_set<const void*, Common::PointerHash> scanned_packets; ///< PERF-SGT-026
    bool ScanPackets(std::span<const u32> dcb, const std::function<bool(const Regs&)>& on_draw,
                     u32 depth, u32& draws_left, u32& builds_left, const u32** stopped_at);

    // PERF-031: the draw pipe. The command thread decodes and keeps `regs`; draws, dispatches
    // and everything that touches the caches or writes guest memory run on the recorder thread
    // in submission order, with the registers brought up to date from regs_dirty.
    static inline thread_local RecorderState* recorder_state = nullptr;
    std::unique_ptr<RecorderState> recorder;
    std::unique_ptr<RecorderState> recorder_b; ///< FEAT-SGT-079: a second recorder's copy
    u32 recorder_b_check = 0;                  ///< compare the copies every that many jobs (0: never)
    u32 recorder_b_jobs = 0;
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_TAG=1 or 2): the command thread decides which chunk a draw
    /// belongs to when it queues it, by the rule the recorder uses (the targets' registers, the
    /// draw's place in its pass), and the job carries that. 0: off.
    u32 chunk_tag_mode = 0;
    u32 chunk_tag_size = 0;
    u64 chunk_tag_key = 0;   ///< command thread: the pass of the last job queued
    u32 chunk_tag_index = 0; ///< command thread: that job's place in its pass
    /// FEAT-SGT-079 (free41, SHADGT_RECORDER_B_EVEN=1 or 2, with _TAG=2 or 3; 0 or unset: today's alternation):
    /// each chunk of a pass goes to the owner with the least cost dealt this frame (1: from the pass's second
    /// chunk, the first stays the first owner's as today; 2: from its first). A pass's first draw and every
    /// other job stay the first owner's and are charged to it. Cost: fixed class weights (hundredths of a
    /// draw on the first owner), SHADGT_RECORDER_B_EVEN_WEIGHTS=draw first owner,draw other owner,dispatch,other
    /// job (default 100,115,130,35). Command thread only.
    /// free52: the most owners dealt to (the tag carries bit 1 "not the first owner" and, from the third owner
    /// on, the owner index in bits 3-7); even_owners is how many are dealt to (2 unless SHADGT_RECORDER_COUNT=3).
    static constexpr u32 EvenOwners = 4;
    u32 even_owners = 2;
    u32 even_deal = 0;
    std::array<u32, 4> even_weights{100, 115, 130, 35};
    std::array<u64, EvenOwners> even_account{};
    u64 even_frame = ~u64{0};
    u64 even_frames = 0; ///< flips queued (the GC thread's own count)
    u64 even_pushed = 0; ///< jobs queued at the last draw/dispatch (the ones between are other jobs)
    u32 even_owner = 0;  ///< the current chunk's owner
    /// FEAT-SGT-079 (free49, SHADGT_RECORDER_B_AFFINITY=1): a chunk's last owner by (pass key, chunk index),
    /// 4096 entries (a collision overwrites: a chunk then goes by cost alone). Command thread only.
    struct AffinityEntry {
        u64 tag = 0;
        u64 frame = 0;
        u32 owner = ~0u;
    };
    static constexpr size_t AffinityEntries = 4096;
    bool even_affinity = false;
    u32 even_run = 0; ///< free49: runs of passes started this frame (free51: of this pass's key)
    std::unique_ptr<AffinityEntry[]> even_affinity_table;
    /// FEAT-SGT-079 (free51, AFFINITY): the runs each pass key started this frame. free49 numbered the runs of
    /// all passes in the frame together, so one dispatch placed otherwise early in a frame renumbered every
    /// later pass's chunks and their entries were never found again; a pass's own count only moves with its
    /// own runs. 512 slots, 8 probes; a frame's pass with no slot gets run ~0.
    struct PassRun {
        u64 key = 0;
        u64 frame = 0; ///< the frame + 1 it was counted in (0: never)
        u32 runs = 0;
    };
    static constexpr size_t PassRunSlots = 512;
    std::unique_ptr<PassRun[]> even_pass_runs;
    u32 NextPassRun(u64 key, u64 frame) {
        const size_t home = size_t((key * 0x9E3779B97F4A7C15ull) >> 55);
        for (size_t probe = 0; probe < 8; ++probe) {
            PassRun& run = even_pass_runs[(home + probe) & (PassRunSlots - 1)];
            if (run.frame != frame + 1) {
                run = PassRun{key, frame + 1, 1};
                return 1;
            }
            if (run.key == key) return ++run.runs;
        }
        return ~0u;
    }
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_NUMBERS=1, count only): the command thread notes each draw
    /// job's tag under the number it queues the job with; the recorder looks its own count of
    /// the jobs up there. They agree when the recorder's count is the command thread's number.
    static constexpr u64 JobTagsSize = 1 << 16;
    std::unique_ptr<std::atomic<u32>[]> job_tags;
    u64 job_number_agrees = 0, job_number_differs = 0, job_number_far = 0; ///< recorder thread
    std::chrono::steady_clock::time_point job_number_reported{};
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_OWN_LISTS=1): each thread leaves its own context (ends and
    /// publishes its list) when the owner changes, instead of the next job doing it on the
    /// other owner's thread.
    bool own_lists = false;
    u64 own_list_trips = 0; ///< recorder thread: times the second thread was asked to leave
    static inline thread_local u32 t_chunk_tag = 0;
    static inline thread_local bool t_second_recorder_thread = false; ///< any recorder past the first (free52)
    static inline thread_local bool t_first_recorder_thread = false; ///< FEAT-SGT-079
    static inline thread_local u32 t_recorder_owner = 0; ///< FEAT-SGT-079 (free52): this recorder thread's owner index
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=1): early-fence windows end by each owner's own
    /// count of jobs done, not by the total.
    bool downstream = false;
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_TAG=3): a second thread that records the second owner's
    /// draws. The recorder hands it one job at a time and waits, so nothing runs at the same
    /// time yet: this shows what depends on which thread records.
    struct SecondRecorder {
        std::atomic<u32> state{0}; ///< 0 idle, 1 work handed over, 2 done, 3 stop
        Common::UniqueFunction<void>* work = nullptr;
        std::atomic<std::thread::id> id{};
        std::exception_ptr failed; ///< what the job threw, rethrown by Run
        /// The register changes of every job since the second thread's last draw, in order,
        /// which it applies to its own copy before it records. Written by the recorder while
        /// the second thread is parked.
        std::vector<u32> pending_delta;
        std::optional<ComputeProgram> pending_cs;
        u64 pending_jobs = 0, applied_jobs = 0, applied_words = 0, differs = 0;
        std::jthread thread;
        void Run(Common::UniqueFunction<void>& job);
        ~SecondRecorder() {
            state.store(3, std::memory_order_release);
            state.notify_all();
        }
    };
    std::unique_ptr<SecondRecorder> second_recorder;
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_QUEUE=1): the command thread queues the second owner's
    /// draws to the second thread's own queue; each owner's copy of the registers gets its own
    /// jobs' changes. Command thread: the blocks the first owner's jobs collected since the
    /// second's last job, and the second owner's changes (with its extents) the first applies
    /// before its next job; the compute program for the second's next job.
    bool second_queue = false;
    RegsDelta<Regs::NumRegs> regs_pending_b;
    std::vector<u32> first_catch_up;
    std::array<CbDbExtent, NUM_COLOR_BUFFERS> catch_up_cb{};
    CbDbExtent catch_up_db{};
    std::optional<ComputeProgram> cs_for_b;
    u64 second_queue_pushed = 0;   ///< command thread: second owner's draws queued
    u64 second_queue_not_own = 0;  ///< second thread: draws recorded while the turn was not its context's
    u64 second_recorder_jobs = 0;
    u64 second_recorder_kept = 0; ///< second-owner draws the recorder kept (the hand-over would be refused)
    std::chrono::steady_clock::time_point second_recorder_reported{};
    /// FEAT-SGT-079 (free52, SHADGT_RECORDER_COUNT=3): recorder threads (owners) in all, and what owners 2 on
    /// have of their own: a register copy, the blocks written since their last job, the compute program for
    /// their next job, their threads. Owner 1 keeps recorder_b, regs_pending_b and cs_for_b.
    u32 recorder_count = 2;
    std::array<std::unique_ptr<RecorderState>, EvenOwners> recorder_more;
    std::array<RegsDelta<Regs::NumRegs>, EvenOwners> regs_pending_more;
    std::array<std::optional<ComputeProgram>, EvenOwners> cs_for_more;
    std::array<std::jthread, EvenOwners> more_threads;
    RecorderState* OwnerState(u32 owner) {
        return owner == 0 ? recorder.get() : owner == 1 ? recorder_b.get() : recorder_more[owner].get();
    }
    RegsDelta<Regs::NumRegs>& PendingOf(u32 owner) {
        return owner == 1 ? regs_pending_b : regs_pending_more[owner];
    }
    std::optional<ComputeProgram>& CsFor(u32 owner) {
        return owner == 1 ? cs_for_b : cs_for_more[owner];
    }

public:
    /// FEAT-SGT-079 (free52): the owner a chunk tag names: 0 without bit 1; else bits 3-7 when they name an
    /// owner from 2 on, else 1 (two owners: always 1, the tag as before).
    static u32 OwnerOfTag(u32 tag) {
        if ((tag & 2) == 0) return 0;
        const u32 index = (tag >> 3) & 31;
        return index >= 2 ? index : 1;
    }
    /// FEAT-SGT-079 (free52): the calling recorder thread's owner index (0 on the first and on other threads).
    static u32 RecorderOwner() {
        return t_recorder_owner;
    }
    /// FEAT-SGT-079 (free52): recorder threads (owners) in all.
    u32 RecorderCount() const {
        return recorder_count;
    }
    /// FEAT-SGT-079: the tag of the job the calling thread is running: 0 none; else bit 0 set,
    /// bit 1 the second recorder's, bit 2 a dispatch, bits 8 up the place in the pass.
    static u32 ChunkTag() {
        return t_chunk_tag;
    }
    /// FEAT-SGT-079: whether the calling thread is the second recorder.
    static bool OnSecondRecorder() {
        return t_second_recorder_thread;
    }
    /// FEAT-SGT-079: whether the calling thread is the first recorder (the draw pipe's own).
    static bool OnFirstRecorder() {
        return t_first_recorder_thread;
    }
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_QUEUE=1): the second thread takes the second owner's
    /// draws from its own queue (set before either recorder thread takes a job).
    bool SecondQueueOn() const {
        return second_queue;
    }
    /// FEAT-SGT-079: whether a second recorder thread runs (SHADGT_RECORDER_B_TAG=3).
    bool HasSecondRecorder() const {
        return second_recorder != nullptr;
    }
    /// FEAT-SGT-079: whether jobs go through the draw pipe (and so carry job numbers).
    static bool DrawPipeWanted();

private:
    std::unique_ptr<DrawPipe> draw_pipe;
    // PERF-063: early fences. The work queued since the last fence ("window") reads guest
    // memory through a capture taken at decode; when all of it does, the fence that ends the
    // window is signaled at decode.
    int early_fences_mode{};
    int early_fences_pending{};                          // EXP-120
    std::chrono::steady_clock::time_point early_fences_at{}; // EXP-120
    std::shared_ptr<Common::ReadCapture> window_capture;
    std::vector<std::pair<VAddr, u64>> window_guards; // PERF-070
    std::atomic<u64> guard_waits_070{};
    std::atomic<u64> guard_wait_us_070{};
    // Captures are reused (a table per window is large); see TakeCapture.
    static std::shared_ptr<Common::ReadCapture> TakeCapture();
    bool window_safe{true};
    std::atomic<u64> fences_decoded{};
    std::atomic<u64> fences_delivered{};
    struct EarlyWindow {
        std::shared_ptr<Common::ReadCapture> capture;
        u64 end_job; // the recorder has recorded the window when it finished this many jobs
        std::array<u64, 4> owner_end{}; // FEAT-SGT-079 (downstream): each owner's jobs queued by then
    };
    /// FEAT-SGT-079: whether a window is recorded (by the total, or by every owner's own count).
    bool WindowDone(const EarlyWindow& window, u64 finished) const;
    std::mutex early_windows_mutex;
    std::deque<EarlyWindow> early_windows;
    struct EarlyStats {
        u64 early{};
        u64 normal{};
        std::map<std::string, u64> unsafe;
        u64 earlier_fence_pending{};
        u64 deferred_pending{};
        u64 recent_readbacks{};
        u64 windows_captured{};
        u64 pages_captured{};
        u64 full{};
    } early_stats;
    std::chrono::steady_clock::time_point early_report{};
    std::atomic<u64> guard_waits{};
    std::atomic<u64> guard_wait_us{};
    std::atomic<u64> guard_skipped_in_wait{};
    std::atomic<bool> recorder_in_wait{};
    std::atomic<bool> pipelined{};
    RegsDelta<Regs::NumRegs> regs_dirty;
    u32 verify_interval{};
    u64 verify_count{};
#ifdef __linux__
    std::atomic<u32> recorder_tid{};
#endif
    // Command buffers being decoded, so writes into them are not reordered after their decoding.
    std::vector<std::span<const u32>> live_cmd_buffers;
    std::unordered_map<std::string_view, std::pair<u64, double>> sync_reasons;
    std::chrono::steady_clock::time_point pipe_report_start{};

    // PERF-031: labels that fence jobs queued to the recorder will write, so a wait on one does
    // not drain the pipe: the recorder waits for it in order instead.
    struct PendingLabel {
        std::vector<u8> bytes;
        u64 job;
    };
    std::mutex pending_labels_mutex;
    std::unordered_map<VAddr, PendingLabel> pending_labels;
    u64 label_jobs{};
    u64 waits_moved{};
#ifndef NDEBUG
    /// DIAG-SGT-027: how WAIT_REG_MEM waits that drain the recorder end, by queue (gfx, asc):
    /// packets reaching the first drain; ended right after it by the label or by a recorded
    /// fence; left for the loop; loop turns; turns with nothing handed to the recorder since
    /// the last drain; of those, turns a recorded fence ended (a skipped drain would have
    /// missed them); turns a queued label write would have satisfied.
    struct WaitDrainTally {
        u64 packets, label_first, fence_first, loops, turns, loop_drains, rechecks,
            loop_end_label, loop_end_fence, idle_wait_us;
    };
    std::array<WaitDrainTally, 2> wait_drains{};
#endif
    /// PERF-SGT-028: the label each waiting compute queue waits on (by vqid + 1), and the label
    /// writes decoded over it since its wait began (RecordLabelWrite, on this thread).
    std::array<VAddr, 16> waited_labels{};
    std::array<u64, 16> label_writes_over_wait{};
    u32 waiting_queues = 0;
    // PERF-035: commands from other threads run on the recorder instead of after a drain.
    u64 commands_recorded{};
    // PERF-048: waits on labels another queue writes, found after letting it decode first.
    u64 waits_moved_after_turns{};
    std::atomic<u64> diag_moved_waits_checked{}; // DIAG-054
    std::atomic<u64> diag_moved_waits_changed{};
    Common::Recycler<std::vector<u32>, 4096> delta_recycler; // PERF-056
    // DIAG-051: graphics submissions through the pipeline: game submit, decoded, recorded,
    // GPU done (microseconds after the submit), and the gap between game submits.
    struct SubmitTiming {
        std::chrono::steady_clock::time_point submitted;
        std::chrono::steady_clock::time_point decoded;
    };
    std::deque<std::chrono::steady_clock::time_point> gfx_submit_times;
    // DIAG-056: the Nsight ranges of each graphics submission (to decoded, to recorded).
    struct SubmitRanges {
        u64 number;
        u64 to_decoded;
        u64 to_recorded;
    };
    std::deque<SubmitRanges> gfx_submit_ranges;
    u64 gfx_submit_number{};
    std::chrono::steady_clock::time_point last_gfx_submit{};
    std::mutex submit_timing_mutex;
    struct SubmitStats {
        u64 count{};
        u64 decode_us{};
        u64 record_us{};
        u64 gpu_us{};
        u64 gpu_count{};
        u64 gap_us{};
        u64 gaps{};
        u64 max_gpu_us{};
        u64 eop_to_submit_us{};
        u64 eop_to_submit_count{};
    } submit_stats;
    // DIAG-050: CPU fault flushes and how long the faulting threads waited for them.
    std::atomic<u64> fault_flushes{};
    std::atomic<u64> fault_flush_wait_us{};
    std::atomic<u64> fault_flush_max_us{};
    // DIAG-047: the label a graphics wait drains for, and how often a queue's job writes it then.
    VAddr waited_label{};
    u64 labels_written_while_waiting{};
    static bool WaitTurnsEnabled();
    /// Records a job that writes `value` at `address` (a fence or WRITE_DATA).
    void RecordLabelWrite(VAddr address, std::vector<u8> value,
                          Common::UniqueFunction<void>&& work);
    /// Whether a queued job will write a value that satisfies the memory wait.
    bool PendingLabelSatisfies(const PM4CmdWaitRegMem& wait);
    /// Runs on the recorder, in order: waits as the command thread would have.
    void RecorderWaitRegMem(const PM4CmdWaitRegMem& wait);

    // PERF-034: the pipeline read-ahead with the draw pipe, on the command thread.
    std::unique_ptr<ReadAheadStates> read_ahead_states;
    bool pipeline_regs_written{};
    // FEAT-SGT-080 (SHADGT_SEEN_SELECT=1): the seen-draw selection is on; a register its state hash
    // reads was written since the last draw; the decoded draw's identity tag.
    bool seen_select{};
    bool seen_regs_written{true};
    u64 decode_draw_tag{};
    bool read_ahead_stopped_early{};
    struct {
        u64 scans;
        double ms;
        u64 rewinds; // FIX-061
    } pipe_read_ahead_stats{};
    /// Queues the state of the graphics draw being decoded when its pipeline registers
    /// changed, and reads ahead while new pipelines keep appearing. PERF-SGT-299: `built`, the
    /// draw's pipeline was selected ahead and is built: its state is not queued.
    void OfferDrawState(u64 sequence, bool built
#ifndef NDEBUG
        , ReadAheadPair::Metadata metadata = {}
#endif
    );
    /// Reads the commands ahead of the command thread and queues the new draw states found.
    void PipeReadAhead();

    void StartDrawPipe();
    void ReportDrawPipe();
    void VerifyRecorderRegs(const Regs& expected);
    /// Runs work on the recorder thread behind everything queued before it (inline without one).
    void Record(Common::UniqueFunction<void>&& work, const char* reason = "command");
    /// PERF-063: a CP DMA; `src`/`src_bytes` the guest memory it reads (0: none),
    /// `writes_memory` whether it writes guest memory (GPU data the CPU may read).
    void RecordDma(Common::UniqueFunction<void>&& work, VAddr src = 0, u64 src_bytes = 0,
                   VAddr dst = 0, u64 dst_bytes = 0);
    /// PERF-070: guards a range GPU work of the current window writes, until it is recorded.
    void GuardGpuWrite(VAddr address, u64 size);
    /// PERF-063: queues work that reads no guest memory and writes none the CPU reads
    /// (submission bookkeeping, markers, fence-ordered waits); it keeps the window safe.
    void RecordSafe(Common::UniqueFunction<void>&& work);
    /// PERF-063: the work queued since the last fence is not all covered by a capture.
    void UnsafeWindow(const char* reason);
    /// PERF-063: whether the graphics fence being decoded may be signaled now.
    bool EarlyFenceAllowed();
    /// PERF-063: after a graphics fence signaled at decode.
    void NoteEarlyFence();
    /// PERF-069: writes a label (WriteData, ReleaseMem) at decode when the fence rules allow
    /// and its page is unprotected; then only the submit runs on the recorder.
    bool TryEarlyLabel(VAddr address, std::span<const u8> value,
                       u32 drain_source, int irq = -1);
    /// PERF-063: the work after a fence goes into a new window.
    void NewWindow();
    void ReportEarlyFences();

public:
    /// PERF-063: a CPU fault on a game thread (see Rasterizer::WaitForEarlyFences).
    void WaitForEarlyFences(VAddr page);
    /// PERF-070: a CPU fault on a game thread on a guarded page waits for the recorder.
    void WaitForGuard(VAddr page);

private:
    /// Records a draw or dispatch together with the registers written since the previous one.
    /// `direct_draw`: a draw packet with its counts in the packet (PERF-047 selects its pipeline
    /// here, while decoding).
    /// PERF-GT7-031: an indirect draw's base vertex and instance SGPRs (its pipeline is
    /// selected ahead with them).
    struct IndirectSgprs {
        u16 vertex;
        u16 instance;
    };
    void RecordDraw(Common::UniqueFunction<void>&& draw, bool compute, bool direct_draw = false,
                    const IndirectSgprs* indirect = nullptr);
    /// MT-005: set by the indexed direct draw packets for the next RecordDraw (its index offset).
    std::optional<u32> staged_index_offset;
    /// Waits for the recorder thread to finish, before the command thread uses the rasterizer.
    bool WaitsYieldToRecorder() const; ///< PERF-GT7-046
    void SyncRecorder(std::string_view reason);
    /// Whether [address, address + size) overlaps a command buffer being decoded.
    bool WritesLiveCommands(VAddr address, u64 size) const;
    void MarkRegs(u32 first, u32 count) {
        regs_dirty.Mark(first, count);
        if ((read_ahead_states || seen_select) && ReadAheadStates::AffectsPipeline(first, count)) {
            pipeline_regs_written = true; // PERF-034
            seen_regs_written = true;     // FEAT-SGT-080
        }
    }
    template <typename T>
    void MarkReg(const T& field) {
        const auto offset = static_cast<u32>(reinterpret_cast<const u8*>(&field) -
                                             reinterpret_cast<const u8*>(regs.reg_array.data()));
        MarkRegs(offset / sizeof(u32), static_cast<u32>((sizeof(T) + 3) / sizeof(u32)));
    }

    std::array<ConstDumpRecord, 256> recent_const_dumps{};
    u64 const_dump_sequence{};
    std::array<ConstDumpRecord, 256> recent_cmd_buffers{};
    u64 cmd_buffer_sequence{};
    std::atomic<u64> submitted_count{}; // DIAG-061
    // PERF-082
    struct LabelRecord {
        std::atomic<u64> seq{};
        VAddr address{};
        u64 size{};
    };
    std::array<LabelRecord, 4096> label_ring{};
    std::atomic<u64> labels_pushed{};
    std::atomic<u64> labels_done{};
    std::atomic<u64> decoding_submit{};
    /// OPT-012: the draw packet RecordDraw records (direct draws), for the prepared-draw check.
    const void* decode_draw_packet{};
    /// FIX-GTS-492: the command memory decoded since the last end-of-pipe interrupt (begin, end):
    /// what the game takes back at the next one. Command thread only.
    std::vector<std::pair<u64, u64>> decoded_command_ranges;

    using CmdBuffer = std::pair<std::span<const u32>, std::span<const u32>>;
    CmdBuffer CopyCmdBuffers(std::span<const u32> dcb, std::span<const u32> ccb);
    Task ProcessGraphics(std::span<const u32> dcb, std::span<const u32> ccb,
                         std::span<const u32> original_dcb = {});
    Task ProcessCeUpdate(std::span<const u32> ccb);
    template <bool is_indirect = false>
    Task ProcessCompute(std::span<const u32> acb, u32 vqid);

    void ProcessCommands();
    void Process(std::stop_token stoken);

    struct GpuQueue {
        std::mutex m_access{};
        std::atomic<u32> dcb_buffer_offset;
        std::atomic<u32> ccb_buffer_offset;
        std::vector<u32> dcb_buffer;
        std::vector<u32> ccb_buffer;
        std::queue<Task::Handle> submits{};
        ComputeProgram cs_state{};
        std::atomic<u32> pending{}; // Compute submissions awaiting decode.
        u32 parked{}; // Accessed only by the command thread.
        /// PERF-GTS-383: the nested command buffers of the submission being decoded, outermost
        /// first (command thread only). The last one not finished is the one to resume.
        std::vector<Task::Handle> nest;
    };
    static bool DirectNestedResume();
    std::array<GpuQueue, NumTotalQueues> mapped_queues{};
    /// PERF-SGT-245: per queue (0 = graphics, vqid + 1 = compute), whether it sent a packet that
    /// orders work since its last dispatch (see OrdersDispatches in liverpool.cpp).
    std::array<bool, 64> guest_synced{};
    std::atomic<u32> num_mapped_queues{1u}; // GFX is always available.
    bool ComputeQueueRunnable() const {
        const u32 count = num_mapped_queues.load(std::memory_order_acquire);
        for (u32 q = 1; q < count; ++q) {
            const auto& queue = mapped_queues[q];
            if (!queue.parked && queue.pending.load(std::memory_order_relaxed)) return true;
        }
        return false;
    }
    u32 gfx_packets_since_yield{};

    VAddr indirect_args_addr{};
    u32 num_counter_pairs{};
    u64 pixel_counter{};

    struct ConstantEngine {
        void Reset() {
            ce_count = 0;
            de_count = 0;
            ce_compare_count = 0;
        }

        [[nodiscard]] u32 Diff() const {
            ASSERT_MSG(ce_count >= de_count, "DE counter is ahead of CE");
            return ce_count - de_count;
        }

        u32 ce_compare_count{};
        u32 ce_count{};
        u32 de_count{};
        static std::array<u8, 48_KB> constants_heap;
    } cblock{};

    Vulkan::Rasterizer* rasterizer{};
    Libraries::VideoOut::VideoOutPort* vo_port{};
    const bool guest_markers_enabled;
    std::jthread process_thread{};
    // Submissions the guest made that are not finished: the recorder thread finishes them when
    // the draw pipe runs. num_tasks counts the ones the command thread has not decoded yet.
    std::atomic<u32> num_submits{};
    std::atomic<u32> num_tasks{};
    std::atomic<u32> num_commands{};
    std::atomic<bool> submit_done{};
    std::mutex submit_mutex;
    std::condition_variable_any submit_cv;
    std::queue<Common::UniqueFunction<void>> command_queue{};
    std::queue<bool> command_frame_end{}; ///< FEAT-SGT-079 (free18): one per command, under submit_mutex
    std::thread::id gpu_id;
#ifdef __linux__
    u32 gpu_tid;
#endif
    s32 curr_qid{-1};
};

} // namespace AmdGpu
