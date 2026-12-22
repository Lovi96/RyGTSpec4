// SPDX-FileCopyrightText: Copyright 2026 shadGT
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>
#include <fmt/format.h>
#include "common/logging/log.h"
#include "common/types.h"
#include "ryty_gpu/native/descriptor_dead_handles.h"
#include "video_core/renderer_vulkan/vk_common.h"

// FEAT-SGT-079 (free15): what the last submits held, printed once after a lost device. The
// sequencer notes each list it replays and seals a summary at each queue submit (the merged
// submits and the splits); counts noted elsewhere are added to the submit open when they were
// noted. On at a configured FREE of 2 or 3 (SHADGT_RECORDER_B_LOST_BOOK=0 off); counters and a
// few stores per list, no waits. The submit that reports the loss is not the one that faulted:
// every submit still in flight is a candidate, so the last Ring are kept, each with the GPU tick
// known done when it was sealed.
// SHADGT_LOST_CHECKPOINTS=1 (opt-in, any level; VK_NV_device_diagnostic_checkpoints): a checkpoint
// before and after each list the sequencer replays, read back from the queue after the loss.
namespace Vulkan::LostBook {

enum Count : u32 {
    ClearPendingLate, ///< a clear-pending (stencil plane or HUD layer) decided by a lower job after a higher one
    PassOnLate,       ///< a pass begin or rewrite that took a clear-pending decided out of order
    Lists,           ///< lists replayed by the sequencer
    Whole,           ///< of them wholly before the last job run
    Overlap,         ///< holding the last job run
    Raised,          ///< run at a key above their first job (published below their owner's last key)
    Hud,             ///< HUD lists (run after later jobs by design)
    ClosedRun,       ///< picked as a closed run's lone list
    ShortPick,       ///< taken while the other owner's mark was short
    ByMark,          ///< a lone list of an open run, by the other owner's mark
    ClearSets,       ///< fast clears set by the sequencer (marker met)
    ClearSetsNoRing, ///< fast clears set with no owner's ring (arrival order)
    PassClear,       ///< pass begins decided at replay: some attachment cleared
    PassLoad,        ///< pass begins decided at replay: all loaded
    Unmaps,          ///< direct-memory pages unmapped (their table entries set to 0)
    Rebinds,         ///< draws bound again under `mutex` (free8's count)
    NullUniformBuf,  ///< null descriptors noted at record, by type
    NullStorageBuf,
    NullSampled,
    NullStorageImage,
    NullUniformTexel,
    NullStorageTexel,
    NullOther,
    Requests,        ///< downstream requests run by the sequencer
    RequestWaits,    ///< of them after a 50 ms mark wait
    IndirectDraws,   ///< FEAT-SGT-079 (free54, stall book): indirect draws and dispatches recorded (record time)
    LargeCmds,       ///< free54: draws or dispatches over the large bound (SizeWatch)
    CountN,
};
inline constexpr const char* kCount[CountN] = {
    "CLEAR-PENDING OUT OF ORDER", "TOOK AN OUT-OF-ORDER CLEAR-PENDING", "lists", "wholly before", "holding the last job", "raised key", "HUD", "closed run", "mark short",
    "by mark", "clears set", "clears set with no ring", "pass begins clear", "pass begins load",
    "pages unmapped", "re-binds", "null uniform buffer", "null storage buffer", "null sampled image",
    "null storage image", "null uniform texel", "null storage texel", "null other", "requests",
    "request mark waits", "indirect draws and dispatches", "large draws or dispatches"};

struct ListNote {
    u64 first = 0, last = 0, key = 0;
    u32 info = 0; ///< owner << 24 | tags << 8 | how picked; tags: 1 whole, 2 overlap, 4 raised, 8 HUD, 16 closed run, 32 mark short
};
struct Submit {
    u64 serial = 0, tick = 0, gpu_done = 0, job_lo = 0, job_hi = 0;
    u32 owners = 0, level = 0, split = 0, notes = 0;
    u32 switched = 0;              ///< FEAT-SGT-079 (free18): its level differs from the submit before
    u64 compiled_from = 0, compiled_to = 0; ///< free18: pipelines compiled since the submit before (NoteCompiled)
    std::array<u64, CountN> n{};
    std::array<ListNote, 8> list{};
    /// FEAT-SGT-079 (free35, SHADGT_STALL_BOOK=1): the semaphores it waits on and signals, with their values.
    u32 waits = 0, signals = 0;
    std::array<u64, 4> wait_sem{}, wait_val{}, signal_sem{}, signal_val{};
    /// FEAT-SGT-079 (free53): written after vkQueueSubmit returned (NoteQueued): 0 not (yet) returned, 1 returned.
    /// With the result and the submitting thread, it tells "never queued" from "queued, never finished".
    std::atomic<u32> queued{0};
    std::atomic<s32> result{0};
    std::atomic<u32> thread{0};
    std::atomic<u64> call_ns{0}; ///< time inside the submit call (lock wait and the call)
    std::atomic<u64> qseq{0};    ///< free55: its place in queue order (queue_seq), with the other queue operations
    Submit() = default;
    Submit(const Submit& o) { *this = o; }
    Submit& operator=(const Submit& o) {
        serial = o.serial, tick = o.tick, gpu_done = o.gpu_done, job_lo = o.job_lo, job_hi = o.job_hi;
        owners = o.owners, level = o.level, split = o.split, notes = o.notes, switched = o.switched;
        compiled_from = o.compiled_from, compiled_to = o.compiled_to, n = o.n, list = o.list;
        waits = o.waits, signals = o.signals, wait_sem = o.wait_sem, wait_val = o.wait_val;
        signal_sem = o.signal_sem, signal_val = o.signal_val;
        queued.store(o.queued.load(std::memory_order_relaxed), std::memory_order_relaxed);
        result.store(o.result.load(std::memory_order_relaxed), std::memory_order_relaxed);
        thread.store(o.thread.load(std::memory_order_relaxed), std::memory_order_relaxed);
        call_ns.store(o.call_ns.load(std::memory_order_relaxed), std::memory_order_relaxed);
        qseq.store(o.qseq.load(std::memory_order_relaxed), std::memory_order_relaxed);
        return *this;
    }
};
/// FEAT-SGT-079 (free53): the thread holding the scheduler's submit_mutex now (0: none) and since when (ns).
inline std::atomic<u32> submit_holder{0};
inline std::atomic<u64> submit_holder_since_ns{0};
/// FEAT-SGT-079 (free55): every queue operation's place in queue order (scheduler submits at NoteQueued, the others
/// at NoteQueueOp), and the last scheduler submit queued (its book serial).
inline std::atomic<u64> queue_seq{0};
inline std::atomic<u64> last_queued_serial{0};
/// free55: a queue operation outside the scheduler's submits (SHADGT_STALL_BOOK): sparse binds and unbinds, the
/// overlay's submit, presents. Written by the calling thread; read by the stall dump.
enum QueueOpKind : u32 { OpArenaBind = 1, OpArenaUnbind, OpDmabufBind, OpOverlaySubmit, OpPresent, OpKinds };
inline constexpr std::array<const char*, OpKinds> kQueueOpNames{
    "?", "sparse bind (arena, at a scheduler submit)", "sparse UNBIND (arena release, waits its fence)",
    "sparse bind (dmabuf import, waits its fence)", "overlay submit (then a queue idle wait under submit_mutex)",
    "present"};
struct QueueOp {
    std::atomic<u64> id{0}; ///< 0: free or being written; else its number (published last)
    u64 seq = 0, after = 0, ns = 0, binds = 0, queue = 0, fence = 0;
    u32 kind = 0, thread = 0, waits = 0, signals = 0;
    s32 result = 0;
    std::array<u64, 2> wait_sem{}, wait_val{}, signal_sem{}, signal_val{};
    std::atomic<u32> fence_state{0}; ///< 0 no fence wait, 1 waiting, 2 returned
    std::atomic<s32> fence_result{0};
    std::atomic<u64> fence_wait_ns{0};
};
/// Sparse binds and unbinds in [0, 32), the last 8 presents and overlay submits in [32, 40) (so presents, 60 or more a
/// second, never push a sparse operation out of the book); numbers are kept apart by the top bit.
inline std::array<QueueOp, 40> queue_ops{};
inline std::atomic<u64> queue_ops_n{0}, queue_ops_other_n{0};
inline constexpr u64 kOtherOps = u64{1} << 63;
inline QueueOp& QueueOpSlot(u64 number) noexcept {
    return (number & kOtherOps) ? queue_ops[32 + (number & ~kOtherOps) % 8] : queue_ops[number % 32];
}
inline std::atomic<bool> queue_ops_on{false}; ///< set at start with the stall book
inline u32 ThreadNo() noexcept {
    static thread_local const u32 id = [] {
        std::ostringstream os;
        os << std::this_thread::get_id();
        return u32(std::strtoul(os.str().c_str(), nullptr, 10));
    }();
    return id;
}
inline u64 NowNsBook() noexcept {
    return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch()).count());
}
/// free55: after the call that queued it (under submit_mutex where the caller holds it). Returns the op's number for
/// FenceWait/FenceDone (0: the book is off). Binary semaphores are given with value 0.
inline u64 NoteQueueOp(QueueOpKind kind, u64 queue, s32 result, u64 binds, u64 fence,
                       std::initializer_list<std::pair<u64, u64>> waits,
                       std::initializer_list<std::pair<u64, u64>> signals) noexcept {
    if (!queue_ops_on.load(std::memory_order_relaxed)) return 0;
    const bool sparse = kind == OpArenaBind || kind == OpArenaUnbind || kind == OpDmabufBind;
    const u64 number = sparse ? queue_ops_n.fetch_add(1, std::memory_order_relaxed) + 1
                              : (queue_ops_other_n.fetch_add(1, std::memory_order_relaxed) + 1) | kOtherOps;
    QueueOp& op = QueueOpSlot(number);
    op.id.store(0, std::memory_order_relaxed);
    op.seq = queue_seq.fetch_add(1, std::memory_order_acq_rel) + 1;
    op.after = last_queued_serial.load(std::memory_order_acquire);
    op.ns = NowNsBook(), op.binds = binds, op.queue = queue, op.fence = fence;
    op.kind = kind, op.thread = ThreadNo(), op.result = result;
    op.waits = 0, op.signals = 0;
    for (const auto& [sem, val] : waits) {
        if (op.waits < 2) op.wait_sem[op.waits] = sem, op.wait_val[op.waits++] = val;
    }
    for (const auto& [sem, val] : signals) {
        if (op.signals < 2) op.signal_sem[op.signals] = sem, op.signal_val[op.signals++] = val;
    }
    op.fence_state.store(0, std::memory_order_relaxed);
    op.fence_result.store(0, std::memory_order_relaxed);
    op.fence_wait_ns.store(0, std::memory_order_relaxed);
    op.id.store(number, std::memory_order_release);
    return number;
}
inline void QueueOpFence(u64 number, bool returned, s32 result = 0) noexcept {
    if (number == 0) return;
    QueueOp& op = QueueOpSlot(number);
    if (op.id.load(std::memory_order_acquire) != number) return;
    if (returned) {
        op.fence_result.store(result, std::memory_order_relaxed);
        op.fence_wait_ns.store(NowNsBook() - op.ns, std::memory_order_relaxed);
    }
    op.fence_state.store(returned ? 2 : 1, std::memory_order_release);
}
inline constexpr u32 Ring = 64; ///< FEAT-SGT-079 (free35): 64 kept (the stall book's reach); Dump prints DumpShown
inline constexpr u32 DumpShown = 16;

inline std::atomic<bool> on{false};
inline std::array<std::atomic<u64>, CountN> pending{}; ///< added by any thread, taken at a seal
// The sequencer's (one thread at a time: the command thread, or the thread that submits).
inline Submit current{};
inline std::array<Submit, Ring> ring{};
inline std::atomic<u64> sealed{0};
/// FEAT-SGT-079 (free56): each sealed submit's tick (by serial, 4096 kept) and the GPU tick known done at the last seal
/// (the stuck-command locator's slot reuse).
inline std::array<std::atomic<u64>, 4096> seal_serial{}, seal_tick{};
inline std::atomic<u64> seal_gpu_done{0};
inline u32 last_level = 0; ///< FEAT-SGT-079 (free18): the last non-zero level sealed

// FEAT-SGT-079 (free18): pipelines compiled (any thread), the last 64 kept; a submit keeps the range
// compiled since the one before.
inline std::array<std::atomic<u64>, 64> compiled{};
inline std::array<std::atomic<u8>, 64> compiled_compute{};
inline std::atomic<u64> compiled_n{0};
inline void NoteCompiled(u64 hash, bool compute) noexcept {
    if (!on.load(std::memory_order_relaxed)) return;
    const u64 at = compiled_n.load(std::memory_order_relaxed);
    compiled[at % compiled.size()].store(hash, std::memory_order_relaxed);
    compiled_compute[at % compiled.size()].store(compute ? 1 : 0, std::memory_order_relaxed);
    compiled_n.fetch_add(1, std::memory_order_release);
}

inline void Add(Count c, u64 n = 1) noexcept {
    if (on.load(std::memory_order_relaxed)) pending[c].fetch_add(n, std::memory_order_relaxed);
}

// Clear-pending decided out of order (NoteOrder's OrderClearPending, late) and the takes of such a
// key: a stencil plane's picture (guest address) or a HUD layer. Any thread.
struct LateEvent {
    std::atomic<u64> key{0}, job{0}, other{0};
    std::atomic<u32> kind{0}; ///< 1 decided late (other: the higher job that decided before), 2 taken
};
inline std::array<LateEvent, 16> late{};
inline std::atomic<u64> late_n{0};
inline std::array<std::atomic<u64>, 32> late_keys{};
inline std::atomic<u64> late_keys_n{0};
inline void NoteLateEvent(u32 kind, u64 key, u64 job, u64 other) noexcept {
    const u64 at = late_n.fetch_add(1, std::memory_order_relaxed);
    LateEvent& e = late[at % late.size()];
    e.key.store(key, std::memory_order_relaxed);
    e.job.store(job, std::memory_order_relaxed);
    e.other.store(other, std::memory_order_relaxed);
    e.kind.store(kind, std::memory_order_release);
}
inline void NoteClearPendingLate(u64 key, u64 job, u64 higher) noexcept {
    if (!on.load(std::memory_order_relaxed)) return;
    Add(ClearPendingLate);
    late_keys[late_keys_n.fetch_add(1, std::memory_order_relaxed) % late_keys.size()].store(
        key, std::memory_order_relaxed);
    NoteLateEvent(1, key, job, higher);
}
/// Where a clear-pending is taken (`taken`: it was set): counted if its key was decided late.
inline void ClearPendingTaken(u64 key, u64 job, bool taken) noexcept {
    if (!taken || !on.load(std::memory_order_relaxed) || late_keys_n.load(std::memory_order_relaxed) == 0) return;
    for (const auto& k : late_keys) {
        if (k.load(std::memory_order_relaxed) == key) {
            Add(PassOnLate);
            NoteLateEvent(2, key, job, 0);
            return;
        }
    }
}
/// The sequencer, as it replays a list.
inline void NoteList(u32 owner, u32 how, u32 tags, u64 first, u64 last, u64 key) noexcept {
    if (!on.load(std::memory_order_relaxed)) return;
    Submit& s = current;
    if (first != 0) {
        s.job_lo = s.job_lo == 0 ? first : std::min(s.job_lo, first);
        s.job_hi = std::max(s.job_hi, last);
    }
    s.owners |= 1u << std::min<u32>(owner, 31);
    if (s.notes < s.list.size()) {
        s.list[s.notes] = {first, last, key, owner << 24 | (tags & 0xffff) << 8 | (how & 0xff)};
    }
    ++s.notes;
}

/// At each queue submit, before it is made: the summary of what it carries.
inline u64 Seal(u64 tick, u64 gpu_done, u32 level, bool split) noexcept {
    if (!on.load(std::memory_order_relaxed)) return 0;
    Submit& s = current;
    for (u32 i = 0; i < CountN; ++i) s.n[i] = pending[i].exchange(0, std::memory_order_relaxed);
    s.tick = tick;
    s.gpu_done = gpu_done;
    s.level = level;
    s.split = split ? 1 : 0;
    const u64 at = sealed.load(std::memory_order_relaxed);
    // free18: against the last submit with jobs (a no-job submit seals level 0).
    s.switched = level != 0 && last_level != 0 && level != last_level ? 1 : 0;
    if (level != 0) last_level = level;
    s.compiled_from = at > 0 ? ring[(at - 1) % Ring].compiled_to : 0;
    s.compiled_to = compiled_n.load(std::memory_order_acquire);
    s.serial = at + 1;
    ring[at % Ring] = s;
    seal_tick[(at + 1) % seal_serial.size()].store(tick, std::memory_order_relaxed); // free56
    seal_serial[(at + 1) % seal_serial.size()].store(at + 1, std::memory_order_release);
    if (gpu_done > seal_gpu_done.load(std::memory_order_relaxed)) seal_gpu_done.store(gpu_done, std::memory_order_relaxed);
    sealed.store(at + 1, std::memory_order_release);
    current = {};
    return at + 1;
}

/// FEAT-SGT-079 (free53): after vkQueueSubmit returned for sealed submit `serial` (Seal's number; 0: none).
inline void NoteQueued(u64 serial, s32 result, u32 thread, u64 call_ns) noexcept {
    if (serial == 0) return;
    Submit& s = ring[(serial - 1) % Ring];
    if (s.serial != serial) return;
    s.result.store(result, std::memory_order_relaxed);
    s.thread.store(thread, std::memory_order_relaxed);
    s.call_ns.store(call_ns, std::memory_order_relaxed);
    s.qseq.store(queue_seq.fetch_add(1, std::memory_order_acq_rel) + 1, std::memory_order_relaxed); // free55
    last_queued_serial.store(serial, std::memory_order_release);
    s.queued.store(1, std::memory_order_release);
}

// FEAT-SGT-079 (free35, SHADGT_STALL_BOOK=1, opt-in, off by default): for a stall (the watchdog's 10 s with the device
// alive), each kept submit's semaphore waits and signals, read against the semaphores' values when the watchdog gives
// up (StallDump), and the last draws and dispatches replayed into the oldest unfinished ones (the command records of
// free25, kept with the submit they were replayed into, with no checkpoint asked of the driver). Off: nothing more
// than before (the command records' one relaxed load).
inline bool StallBookRequested() {
    static const bool requested = [] {
        const char* env = std::getenv("SHADGT_STALL_BOOK");
        return env && (env[0] == '1' || env[0] == '2');
    }();
    return requested;
}
/// FEAT-SGT-079 (free38): SHADGT_STALL_BOOK=1 is the full book (the command records too: a note per command at record and
/// one more ring call at replay, which slows the recorders and changes their arrival order). =2 is the light book: only
/// each submit's waits and signals (noted by the sequencer at the submit), printed against the values at give-up;
/// nothing per command on either side.
inline bool StallBookFull() {
    static const bool full = [] {
        const char* env = std::getenv("SHADGT_STALL_BOOK");
        return env && env[0] == '1';
    }();
    return full;
}
/// Names for the semaphores the stall book prints (the work timeline, the feed, the arena).
inline std::array<std::atomic<u64>, 8> sem_handles{};
inline std::array<std::atomic<const char*>, 8> sem_names{};
inline void NameSemaphore(u64 handle, const char* name) noexcept {
    if (!StallBookRequested() || handle == 0) return;
    for (u32 i = 0; i < sem_handles.size(); ++i) {
        u64 free = 0;
        if (sem_handles[i].load(std::memory_order_acquire) == handle) return;
        if (sem_handles[i].compare_exchange_strong(free, handle, std::memory_order_acq_rel)) {
            sem_names[i].store(name, std::memory_order_release);
            return;
        }
    }
}
inline const char* SemaphoreName(u64 handle) noexcept {
    for (u32 i = 0; i < sem_handles.size(); ++i) {
        if (sem_handles[i].load(std::memory_order_acquire) == handle) {
            const char* name = sem_names[i].load(std::memory_order_acquire);
            return name ? name : "named";
        }
    }
    return "unnamed";
}
/// The sequencer, before Seal: the submit's waits and signals.
inline void NoteSemaphores(u32 waits, const u64* wait_sem, const u64* wait_val, u32 signals, const u64* signal_sem,
                           const u64* signal_val) noexcept {
    Submit& s = current;
    s.waits = std::min<u32>(waits, 4), s.signals = std::min<u32>(signals, 4);
    for (u32 i = 0; i < s.waits; ++i) s.wait_sem[i] = wait_sem[i], s.wait_val[i] = wait_val[i];
    for (u32 i = 0; i < s.signals; ++i) s.signal_sem[i] = signal_sem[i], s.signal_val[i] = signal_val[i];
}

// Checkpoints (SHADGT_LOST_CHECKPOINTS=1).
inline std::atomic<bool> checkpoints{false};
/// FEAT-SGT-079 (free35): the command records are kept (checkpoints, or the stall book).
inline std::atomic<bool> records{false};
inline constexpr u64 MarkerSlots = 4096;
struct Marker {
    std::atomic<u64> id{0}, first{0}, last{0}, info{0};
};
inline std::array<Marker, MarkerSlots> markers{};
inline std::atomic<u64> marker_next{0};
inline bool CheckpointsRequested() {
    static const bool requested = [] {
        const char* env = std::getenv("SHADGT_LOST_CHECKPOINTS");
        return env && env[0] == '1';
    }();
    return requested;
}
/// The sequencer: before (end = false) and after (end = true) a list it replays.
inline void Checkpoint(vk::CommandBuffer cmd, u32 owner, u64 first, u64 last, bool end) noexcept {
    if (!checkpoints.load(std::memory_order_relaxed)) return;
    const auto set = VULKAN_HPP_DEFAULT_DISPATCHER.vkCmdSetCheckpointNV;
    if (!set) return;
    const u64 id = marker_next.fetch_add(1, std::memory_order_relaxed) + 1;
    Marker& m = markers[id % MarkerSlots];
    m.first.store(first, std::memory_order_relaxed);
    m.last.store(last, std::memory_order_relaxed);
    m.info.store(u64(owner) << 1 | (end ? 1 : 0) | (sealed.load(std::memory_order_relaxed) + 1) << 8,
                 std::memory_order_relaxed);
    m.id.store(id, std::memory_order_release);
    // An opaque number; the driver never reads through it.
    set(static_cast<VkCommandBuffer>(cmd), reinterpret_cast<const void*>(uintptr_t(id)));
}

// FEAT-SGT-079 (free25, SHADGT_LOST_CHECKPOINTS=1): a checkpoint before each draw, dispatch, copy, clear,
// fill, barrier and pass begin/end recorded through CmdBuf, inside the lists too, each with a small record
// made at record (the command's arguments, the recorder and job, the draw's pipeline and binds) and given its
// number where it is replayed, so the numbers follow the GPU's order within a list. Nothing when off: one
// relaxed load per command. Commands recorded outside CmdBuf (the RHI lists' write-back and fill passes)
// have none.
enum CmdKind : u32 {
    CkDraw, CkDrawIndexed, CkDrawIndirect, CkDrawIndexedIndirect, CkDrawIndirectCount, CkDrawIndexedIndirectCount,
    CkDispatch, CkDispatchIndirect, CkCopyBuffer, CkCopyBufferToImage, CkCopyImageToBuffer, CkCopyImage, CkResolve,
    CkBlit, CkClearColor, CkClearDepth, CkFill, CkUpdate, CkBarrier, CkPassBegin, CkPassEnd, CkQueryCopy, CkKinds,
};
inline constexpr const char* kCmdKind[CkKinds] = {
    "draw (vertices, instances, first vertex, first instance)",
    "draw indexed (indices, instances, first index, vertex offset, first instance)",
    "draw indirect (buffer, offset, draws, stride)",
    "draw indexed indirect (buffer, offset, draws, stride)",
    "draw indirect count (buffer, offset, count buffer, count offset, max draws, stride)",
    "draw indexed indirect count (buffer, offset, count buffer, count offset, max draws, stride)",
    "dispatch (x, y, z)",
    "dispatch indirect (buffer, offset)",
    "copy buffer (source, destination, regions, first region's source offset, destination offset, size)",
    "copy buffer to image (source, image, regions, first region's buffer offset)",
    "copy image to buffer (image, destination, regions, first region's buffer offset)",
    "copy image (source, destination, regions)",
    "resolve image (source, destination, regions)",
    "blit image (source, destination)",
    "clear colour image (image, ranges)",
    "clear depth/stencil image (image, ranges)",
    "fill buffer (destination, offset, size, data)",
    "update buffer (destination, offset, size)",
    "barrier (memory, buffer, image barriers, first two images)",
    "pass begin (colour attachments, first colour view, depth view, width, height)",
    "pass end",
    "copy query results (pool, first, count, destination, offset)",
};
/// FEAT-SGT-079 (free25c): a buffer-to-image copy's regions (the first and the last), at record.
struct CopyRegions {
    u32 count = 0, first_mip = 0, first_layer = 0, first_layers = 0, last_mip = 0, last_layers = 0;
    u32 first_w = 0, first_h = 0, first_d = 0, last_w = 0, last_h = 0, last_d = 0;
    u64 last_offset = 0;
};
/// FEAT-SGT-079 (free25c): what the caller knows of a buffer-to-image copy (the sequencer's S7 tickets).
struct CopyNote {
    u32 from = 0; ///< 0 not known (a recorder's upload), 1 an S7 ticket at its taker's point, 2 at a later user's
    u32 img_w = 0, img_h = 0, img_d = 0, img_mips = 0, img_layers = 0, img_format = 0;
    u32 given_up = 0; ///< the image's entry gave it up before the settle (held by the ticket)
    u32 untiled = 0;  ///< the source is the untile scratch the snapshot was untiled into
    u64 made_job = 0, src_size = 0, ticket_job = 0, ticket_gen = 0;
    CopyRegions regions{};
};
struct CmdNote {
    u32 kind = 0, owner = 0;
    u32 where = 0; ///< 0 the session's list, 1 an upload buffer, 2 a recorder's list (slot), 3 direct
    /// Since the thread's last draw or dispatch: null storage descriptors in its descriptor writes (the handle check,
    /// at record, kept sets too) and null storage bindings the shader writes (NoteNullStorage).
    u32 null_storage = 0, null_written = 0;
    u32 index_type = 0, vertex_count = 0;
    u64 job = 0;
    std::array<u64, 6> a{};
    u64 pipe = 0, stage0 = 0, stage1 = 0; ///< a draw's or dispatch's pipeline key hash and programs (VS or CS, FS)
    u64 index_buffer = 0, index_offset = 0, index_guest = 0, index_bytes = 0;
    std::array<u64, 2> vertex_buffer{}, vertex_offset{};
    CopyNote copy{}; ///< free25c: a buffer-to-image copy's
};
struct CmdSlot {
    std::atomic<u64> id{0};
    CmdNote note{};
    u64 serial = 0; ///< FEAT-SGT-079 (free25d): its record's number (a pass begin's attachments are found by it)
    u64 list_first = 0, list_last = 0;
    u32 list_owner = 0; ///< the owner + 1 (0: no list the sequencer picked; zero, so the slots take no file space)
    u64 submit = 0; ///< FEAT-SGT-079 (free35): the lost book's number of the submit it was replayed into
};
inline constexpr u64 CmdSlots = 16384;
inline std::array<CmdSlot, CmdSlots> cmd_slots{};
/// The recording thread's: the last binds and pipeline noted, carried into its next draw's record.
inline thread_local CmdNote t_cmd{};
/// free25c: the caller's facts for its next buffer-to-image copy, and that copy's regions.
inline thread_local CopyNote t_copy_from{};
inline thread_local CopyRegions t_regions{};
/// The sequencer's: the list it is replaying (owner ~0: none picked).
inline thread_local u32 t_list_owner = ~0u;
inline thread_local u64 t_list_first = 0, t_list_last = 0;
/// The renderer's: the job and recorder of the calling thread.
inline std::atomic<u64 (*)()> job_of{nullptr};
inline std::atomic<u32 (*)()> owner_of{nullptr};
inline bool CommandsOn() noexcept {
    return records.load(std::memory_order_relaxed); // FEAT-SGT-079 (free35): checkpoints or the stall book
}

// FEAT-SGT-079 (free54, SHADGT_STALL_BOOK=1 or 2): the size of each draw and dispatch at record time, for a stall whose
// batch waits on nothing and never ends. Large ones (a draw of 4M vertices x instances or more, a dispatch of 1M
// groups or more or any side over 65535) go to a ring with their job, owner and the thread's last bound pipeline,
// printed by the stall dump for the unfinished submits' jobs; past the sane bound (256M vertices x instances; a
// dispatch beyond the device's per-axis limit or of 2^30 groups, free55) they are logged at once (the first 16).
// Off: one relaxed load per draw.
inline std::atomic<bool> size_watch{false};
inline thread_local u64 t_bound_pipeline = 0; ///< the thread's last bindPipeline handle (size watch on only)
struct LargeCmd {
    std::atomic<u64> id{0};
    u64 job = 0, size = 0, pipeline = 0;
    u32 kind = 0, owner = 0;
    std::array<u64, 3> a{};
};
inline std::array<LargeCmd, 256> large_cmds{};
inline std::atomic<u64> large_n{0};
inline constexpr u64 kLargeDraw = u64{1} << 22, kSaneDraw = u64{1} << 28;
inline constexpr u64 kLargeGroups = u64{1} << 20; ///< free55: the dispatch's sane bound is WatchDispatch's
inline void NoteLargeCmd(u32 kind, u64 size, bool insane, const std::array<u64, 3>& a) noexcept {
    const auto job_fn = job_of.load(std::memory_order_relaxed);
    const auto owner_fn = owner_of.load(std::memory_order_relaxed);
    const u64 job = job_fn ? job_fn() : 0;
    const u32 owner = owner_fn ? owner_fn() : 0;
    const u64 id = large_n.fetch_add(1, std::memory_order_relaxed) + 1;
    LargeCmd& c = large_cmds[id % large_cmds.size()];
    c.id.store(0, std::memory_order_relaxed);
    c.job = job, c.size = size, c.pipeline = t_bound_pipeline, c.kind = kind, c.owner = owner, c.a = a;
    c.id.store(id, std::memory_order_release);
    Add(LargeCmds);
    if (!insane) return;
    static std::atomic<u32> logged{0};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 16) {
        LOG_ERROR(Render_Vulkan,
                  "FEAT-SGT-079 free54: a {} past the sane bound at record: {} {} x {} x {} (size {}), job {}, owner {}, "
                  "pipeline {:#x}",
                  kind == 0 ? "draw" : "dispatch", kind == 0 ? "count x instances" : "groups", a[0], a[1], a[2], size,
                  job, owner, t_bound_pipeline);
    }
}
inline void WatchDraw(u32 kind, u64 count, u64 instances) noexcept {
    if (!size_watch.load(std::memory_order_relaxed)) [[likely]] return;
    const u64 size = count * std::max<u64>(instances, 1);
    const bool insane = size >= kSaneDraw;
    if (size >= kLargeDraw) NoteLargeCmd(kind, size, insane, {count, instances, 0});
}
/// FEAT-SGT-079 (free55): the device's maxComputeWorkGroupCount per axis (set at start; until then no axis limit).
/// free54 took 65535 for every side and skipped the game's 1D dispatches (x up to 139264); this device's limit is
/// printed at start with the stall book or the guard.
inline std::array<std::atomic<u64>, 3> max_groups{0xffffffffu, 0xffffffffu, 0xffffffffu}; ///< unknown: never past
/// free55: a dispatch is past the sane bound only beyond the device's limit on an axis (undefined behaviour in Vulkan)
/// or with 2^30 groups or more in all; the large-command ring keeps 1M groups or more, as before.
inline constexpr u64 kSaneGroupsTotal = u64{1} << 30;
inline void WatchDispatch(u32 kind, u64 x, u64 y, u64 z) noexcept {
    if (!size_watch.load(std::memory_order_relaxed)) [[likely]] return;
    const u64 groups = x * y * z;
    const bool over_limit = x > max_groups[0].load(std::memory_order_relaxed) ||
                            y > max_groups[1].load(std::memory_order_relaxed) ||
                            z > max_groups[2].load(std::memory_order_relaxed);
    const bool insane = over_limit || groups >= kSaneGroupsTotal;
    if (groups >= kLargeGroups || insane) NoteLargeCmd(kind, groups, insane, {x, y, z});
}
inline void WatchIndirect() noexcept {
    if (size_watch.load(std::memory_order_relaxed)) [[unlikely]] Add(IndirectDraws);
}
inline void WatchPipeline(u64 pipeline) noexcept {
    if (size_watch.load(std::memory_order_relaxed)) [[unlikely]] t_bound_pipeline = pipeline;
}
/// At a draw or dispatch, before it is recorded: its pipeline, programs and guest indices.
inline void NotePipe(u64 pipe, u64 stage0, u64 stage1, u64 index_guest = 0, u64 index_bytes = 0) noexcept {
    if (!CommandsOn()) return;
    t_cmd.pipe = pipe, t_cmd.stage0 = stage0, t_cmd.stage1 = stage1;
    t_cmd.index_guest = index_guest, t_cmd.index_bytes = index_bytes;
}
inline void NoteNullDescriptor() noexcept {
    if (CommandsOn()) ++t_cmd.null_storage;
}
inline void NoteNullWritten() noexcept {
    if (CommandsOn()) ++t_cmd.null_written;
}
inline void NoteIndexBind(u64 buffer, u64 offset, u32 type) noexcept {
    if (!CommandsOn()) return;
    t_cmd.index_buffer = buffer, t_cmd.index_offset = offset, t_cmd.index_type = type;
}
inline void NoteVertexBind(u32 first, u32 count, const u64* buffers, const u64* offsets) noexcept {
    if (!CommandsOn()) return;
    if (first == 0) t_cmd.vertex_count = count;
    for (u32 i = 0; i < count && first + i < 2; ++i) {
        t_cmd.vertex_buffer[first + i] = buffers[i], t_cmd.vertex_offset[first + i] = offsets[i];
    }
}
/// The record of a command, at record.
inline CmdNote NoteNow(u32 kind, u32 where, const std::array<u64, 6>& a) noexcept {
    CmdNote n = t_cmd;
    n.kind = kind, n.where = where, n.a = a;
    if (kind == CkCopyBufferToImage) { // free25c
        n.copy = t_copy_from;
        n.copy.regions = t_regions;
    }
    t_regions = {};
    const auto job = job_of.load(std::memory_order_relaxed);
    const auto owner = owner_of.load(std::memory_order_relaxed);
    n.job = job ? job() : 0;
    n.owner = owner ? owner() : ~0u;
    const bool work = kind <= CkDispatchIndirect;
    if (work) t_cmd.null_storage = t_cmd.null_written = 0; // the next draw's own
    if (!work) n.pipe = n.stage0 = n.stage1 = n.index_guest = n.index_bytes = 0, n.null_storage = n.null_written = 0;
    return n;
}
/// FEAT-SGT-079 (free25b): the records wait for their replay here, not in the command ring: the ring
/// carries only the record's number (free25 put the ~200-byte record in the ring beside every command,
/// which filled a recorder's ring while it held `mutex`: a lock-up). Made when the checkpoints are turned on.
struct NoteSlot {
    std::atomic<u64> serial{0};
    CmdNote note{};
};
inline constexpr u64 NoteSlots = u64{1} << 17;
inline std::unique_ptr<NoteSlot[]> notes;
inline std::atomic<u64> note_next{0};
inline std::atomic<u64> notes_overwritten{0};
inline u64 StoreNote(const CmdNote& note) noexcept {
    const u64 serial = note_next.fetch_add(1, std::memory_order_relaxed) + 1;
    NoteSlot& s = notes[serial % NoteSlots];
    s.serial.store(0, std::memory_order_relaxed);
    s.note = note;
    s.serial.store(serial, std::memory_order_release);
    return serial;
}
/// FEAT-SGT-079 (free25d): a pass begin's attachments, beside its record (found by the record's number): the
/// views, their layouts, and which load ops clear, as recorded and (the sequencer-decided ones) as replayed.
struct PassNote {
    std::atomic<u64> serial{0};
    u32 colors = 0, width = 0, height = 0, decided_later = 0;
    std::array<u64, 3> views{}; ///< colour 0, colour 1, depth (or stencil)
    std::array<u32, 3> layouts{};
    u32 ops_record = 0; ///< a clearing load op: bits 0-7 colours, 8 depth, 9 stencil
    u32 ops_replay = 0; ///< the same as decided where it was replayed, bit 31 set once it was
};
inline constexpr u64 PassSlots = 4096;
inline std::unique_ptr<PassNote[]> passes; ///< made with `notes`
inline u32 PassOps(const vk::RenderingInfo& info) noexcept {
    u32 ops = 0;
    for (u32 i = 0; i < info.colorAttachmentCount && i < 8; ++i) {
        ops |= u32(info.pColorAttachments[i].loadOp == vk::AttachmentLoadOp::eClear) << i;
    }
    if (info.pDepthAttachment) ops |= u32(info.pDepthAttachment->loadOp == vk::AttachmentLoadOp::eClear) << 8;
    if (info.pStencilAttachment) ops |= u32(info.pStencilAttachment->loadOp == vk::AttachmentLoadOp::eClear) << 9;
    return ops;
}
inline void NotePass(u64 serial, const vk::RenderingInfo& info, bool decided_later) noexcept {
    if (serial == 0 || !passes) return;
    PassNote& p = passes[serial % PassSlots];
    p.serial.store(0, std::memory_order_relaxed);
    p.colors = info.colorAttachmentCount, p.width = info.renderArea.extent.width;
    p.height = info.renderArea.extent.height, p.decided_later = decided_later ? 1u : 0u;
    p.views = {}, p.layouts = {};
    for (u32 i = 0; i < info.colorAttachmentCount && i < 2; ++i) {
        p.views[i] = reinterpret_cast<u64>(static_cast<VkImageView>(info.pColorAttachments[i].imageView));
        p.layouts[i] = u32(info.pColorAttachments[i].imageLayout);
    }
    const vk::RenderingAttachmentInfo* ds = info.pDepthAttachment ? info.pDepthAttachment : info.pStencilAttachment;
    if (ds) p.views[2] = reinterpret_cast<u64>(static_cast<VkImageView>(ds->imageView)), p.layouts[2] = u32(ds->imageLayout);
    p.ops_record = PassOps(info), p.ops_replay = 0;
    p.serial.store(serial, std::memory_order_release);
}
/// The sequencer, at a sequencer-decided begin, before it is recorded: the load ops it decided.
inline void NotePassReplay(u64 serial, const vk::RenderingInfo& info) noexcept {
    if (serial == 0 || !passes) return;
    PassNote& p = passes[serial % PassSlots];
    if (p.serial.load(std::memory_order_acquire) == serial) p.ops_replay = PassOps(info) | 1u << 31;
}
/// free25d: a handle's state now in the handle check's sets (kind: DeadHandles::DeadKind).
inline std::string HandleState(u64 value, int kind) {
    if (value == 0) return "null";
    Native::DeadHandles::DeadInfo info{};
    const int state = Native::DeadHandles::StateOf(value, kind, info);
    if (!Native::DeadHandles::track.load(std::memory_order_relaxed)) return "not tracked (handle check off)";
    if (state == 0) return "live as far as the check knows";
    const std::string unlink = info.rule ? fmt::format("given up by {} (guest {:#x}..{:#x}) on job {}, jobs taken {}",
                                                       info.rule, info.begin, info.end, info.rule_job, info.rule_taken)
                                         : std::string{"given up where no rule is noted"};
    if (state == 1) return fmt::format("GIVEN UP, not destroyed yet: {}", unlink);
    return fmt::format("DESTROYED (#{} at {} on thread {}, job {}, jobs taken {}): {}", info.serial,
                       info.site ? info.site : "a site with no label", info.thread, info.job, info.taken, unlink);
}

/// FEAT-SGT-079 (free56): the device the stall book reads semaphores and queries with (set at start with the book).
inline VkDevice book_device = VK_NULL_HANDLE;

// FEAT-SGT-079 (free56, SHADGT_STALL_BOOK=1 with SHADGT_STALL_LOCATOR=N, opt-in, off by default): the stuck-command
// locator. A timestamp (bottom of pipe: written once every command before it has finished) before every Nth command
// replayed into the session's list or a recorder's list (SetCommandCheckpoint, so the full book only), and before and
// after each list the sequencer runs in the primary. At give-up the stamps of the unfinished submits are read without
// waiting: the last one available and the first one not bracket where the GPU stopped. Upload-buffer commands and
// commands recorded directly (no ring) get none: their place in the GPU's order is not known here. Off: one relaxed
// load per command record (records exist only with the full book or the checkpoints).
inline u32 LocatorEvery() {
    static const u32 every = [] {
        const char* env = std::getenv("SHADGT_STALL_LOCATOR");
        if (!env || !*env) return 0u;
        return u32(std::strtoul(env, nullptr, 10));
    }();
    return every;
}
inline std::atomic<bool> locator_on{false};
inline std::atomic<bool> locator_frozen{false}; ///< set by the dump: no more resets or stamps
inline VkQueryPool loc_pool = VK_NULL_HANDLE;
inline constexpr u64 LocSlots = u64{1} << 16;
enum LocKind : u32 { LocCommand, LocListStart, LocListEnd };
struct LocSlot {
    std::atomic<u64> id{0};
    u64 cmd = 0;    ///< the command record (cmd_slots) the stamp precedes, or the first record after it
    u64 submit = 0; ///< the lost book's number of the submit it went into
    u64 order = 0;  ///< its place in the submit's GPU order: list << 40 | phase << 32 | n
    u64 first = 0, last = 0;
    u64 cb = 0;     ///< the command buffer it was written into (stamps are in GPU order within one, by id)
    u32 owner = 0;  ///< owner + 1 (0: no list the sequencer picked)
    u32 list_no = 0, cmd_n = 0, kind = 0;
};
inline std::unique_ptr<LocSlot[]> loc_slots;
inline std::atomic<u64> loc_next{0};
inline std::atomic<u64> loc_skipped{0}; ///< stamps not made: the slot's last stamp's submit not known done
/// free56: a slot's query is reset by the host only once the submit of its last stamp is known done (or 4096 old).
inline bool SubmitKnownDone(u64 serial) noexcept {
    const auto at = serial % seal_serial.size();
    if (seal_serial[at].load(std::memory_order_acquire) != serial) return serial + seal_serial.size() <= sealed.load();
    return seal_tick[at].load(std::memory_order_relaxed) <= seal_gpu_done.load(std::memory_order_relaxed);
}
inline thread_local u64 t_loc_list_key = 0;    ///< the sequencer's: the list (or primary stretch) being counted
inline thread_local u32 t_loc_n = 0;           ///< its commands so far
inline thread_local u64 t_loc_list_first_cmd = 0; ///< the first record number of the list being replayed
inline void LocatorStart(VkDevice device) {
    if (!StallBookFull() || LocatorEvery() == 0 || !device || loc_pool) return;
    const auto create = VULKAN_HPP_DEFAULT_DISPATCHER.vkCreateQueryPool;
    const auto reset = VULKAN_HPP_DEFAULT_DISPATCHER.vkResetQueryPool;
    if (!create || !reset || !VULKAN_HPP_DEFAULT_DISPATCHER.vkCmdWriteTimestamp ||
        !VULKAN_HPP_DEFAULT_DISPATCHER.vkGetQueryPoolResults) {
        LOG_ERROR(Render_Vulkan, "FEAT-SGT-079 free56: SHADGT_STALL_LOCATOR asked, but the query functions are not loaded");
        return;
    }
    VkQueryPoolCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    info.queryType = VK_QUERY_TYPE_TIMESTAMP;
    info.queryCount = u32(LocSlots);
    VkQueryPool pool = VK_NULL_HANDLE;
    if (create(device, &info, nullptr, &pool) != VK_SUCCESS) {
        LOG_ERROR(Render_Vulkan, "FEAT-SGT-079 free56: SHADGT_STALL_LOCATOR: the query pool could not be made");
        return;
    }
    reset(device, pool, 0, u32(LocSlots));
    loc_slots = std::make_unique<LocSlot[]>(LocSlots);
    loc_pool = pool;
    locator_on.store(true, std::memory_order_release);
    LOG_WARNING(Render_Vulkan, "FEAT-SGT-079 free56 (SHADGT_STALL_LOCATOR={}): a timestamp before every {} commands "
                               "replayed into a list and around each list the sequencer runs; read at a stall",
                LocatorEvery(), LocatorEvery());
}
inline void LocStamp(VkCommandBuffer cmd, u32 kind, u64 cmd_id, u32 owner1, u64 first, u64 last, u32 list_no,
                     u32 phase, u32 n) noexcept {
    if (!cmd || locator_frozen.load(std::memory_order_relaxed)) return;
    const u64 submit = sealed.load(std::memory_order_relaxed) + 1;
    const u64 id = loc_next.fetch_add(1, std::memory_order_relaxed) + 1;
    LocSlot& s = loc_slots[id % LocSlots];
    // The slot's query is reset by the host: only once the submit of its last stamp is known done.
    if (s.id.load(std::memory_order_acquire) != 0 && (s.submit >= submit || !SubmitKnownDone(s.submit))) {
        loc_skipped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const u32 query = u32(id % LocSlots);
    s.id.store(0, std::memory_order_relaxed);
    VULKAN_HPP_DEFAULT_DISPATCHER.vkResetQueryPool(book_device, loc_pool, query, 1);
    s.cmd = cmd_id, s.submit = submit, s.first = first, s.last = last, s.owner = owner1, s.cb = u64(uintptr_t(cmd));
    s.list_no = list_no, s.cmd_n = n, s.kind = kind;
    s.order = u64(list_no) << 40 | u64(phase) << 32 | n;
    s.id.store(id, std::memory_order_release);
    VULKAN_HPP_DEFAULT_DISPATCHER.vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, loc_pool, query);
}
/// The sequencer, before it replays a list's chunk (ReplayChunk): where the list's records start.
inline void LocBeforeList() noexcept {
    if (locator_on.load(std::memory_order_relaxed)) t_loc_list_first_cmd = marker_next.load(std::memory_order_relaxed) + 1;
}
/// The sequencer, in the primary, right before (start) and after (end) it runs a list.
inline void LocList(vk::CommandBuffer primary, bool start, u32 owner, u64 first, u64 last) noexcept {
    if (!locator_on.load(std::memory_order_relaxed)) [[likely]] return;
    const u32 list_no = on.load(std::memory_order_relaxed) ? current.notes : 0;
    LocStamp(static_cast<VkCommandBuffer>(primary), start ? LocListStart : LocListEnd,
             start ? t_loc_list_first_cmd : marker_next.load(std::memory_order_relaxed) + 1, owner + 1, first, last,
             list_no, start ? 1 : 3, 0);
}

// FEAT-SGT-079 (free56, SHADGT_STALL_BOOK=1 or 2): each list's life, checked where it is begun, ended and run.
// A list (a secondary command buffer) counts a generation at each begin. Faults, counted and the first 16 logged:
// begun again while the submit that last ran it is not done (or not even sealed), run twice in one generation, run
// before its end, run without a begin seen, and (full book: the pass begin and end records) a pass begun inside a
// pass, ended outside one, a list ended or run with its pass open, a list run inside the primary's pass. The pass
// begins and ends of raw command buffers outside CmdBuf (the RHI's parallel pass recording) are not seen. Off: one
// relaxed load where a list is begun, ended and run.
inline std::atomic<bool> list_checks{false};
struct ListLife {
    u64 gen = 0, ended = 0, ran = 0, ran_submit = 0;
    s32 depth = 0;
};
inline std::mutex life_mutex;
inline std::unordered_map<u64, ListLife> life;
enum LifeFaultKind : u32 {
    FaultResetPending, FaultResetUnsealed, FaultRunTwice, FaultRunUnended, FaultRunUntracked, FaultBeginInPass,
    FaultEndNoPass, FaultEndInPass, FaultRunListOpen, FaultRunInPass, LifeFaults
};
inline constexpr std::array<const char*, LifeFaults> kLifeFault{
    "BEGUN AGAIN WHILE ITS LAST SUBMIT IS NOT DONE", "BEGUN AGAIN BEFORE ITS LAST SUBMIT WAS SEALED",
    "RUN TWICE IN ONE GENERATION", "RUN BEFORE ITS END", "run with no begin seen (not an RHI list)",
    "PASS BEGUN INSIDE A PASS", "PASS ENDED WITH NONE OPEN", "LIST ENDED WITH ITS PASS OPEN",
    "LIST RUN WITH ITS PASS OPEN", "LIST RUN INSIDE THE PRIMARY'S PASS"};
inline std::array<std::atomic<u64>, LifeFaults> life_faults{};
inline std::atomic<u64> life_begins{0}, life_runs{0};
inline u64 Handle64(VkCommandBuffer cmd) noexcept {
    return reinterpret_cast<u64>(cmd);
}
inline void NoteLifeFault(u32 fault, u64 handle, u64 a = 0, u64 b = 0) noexcept {
    life_faults[fault].fetch_add(1, std::memory_order_relaxed);
    static std::atomic<u32> logged{0};
    if (fault != FaultRunUntracked && logged.fetch_add(1, std::memory_order_relaxed) < 16) {
        LOG_ERROR(Render_Vulkan, "FEAT-SGT-079 free56 list life: {} (command buffer {:#x}; {} {}; submit being made #{})",
                  kLifeFault[fault], handle, a, b, sealed.load(std::memory_order_relaxed) + 1);
    }
}
/// Where a secondary list is begun (the RHI's BeginHere; for a ring list, where the ring is replayed).
inline void ListBegun(VkCommandBuffer cmd) noexcept {
    if (!list_checks.load(std::memory_order_relaxed)) [[likely]] return;
    const u64 h = Handle64(cmd);
    std::scoped_lock lock{life_mutex};
    ListLife& l = life[h];
    life_begins.fetch_add(1, std::memory_order_relaxed);
    if (l.ran_submit != 0 && l.ran == l.gen) {
        const u64 sealed_now = sealed.load(std::memory_order_acquire);
        if (l.ran_submit > sealed_now) {
            NoteLifeFault(FaultResetUnsealed, h, l.ran_submit, sealed_now);
        } else if (const Submit& s = ring[(l.ran_submit - 1) % Ring];
                   s.serial == l.ran_submit && s.signals != 0 && book_device) {
            const auto get = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetSemaphoreCounterValue;
            u64 value = 0;
            if (get && get(book_device, reinterpret_cast<VkSemaphore>(uintptr_t(s.signal_sem[0])), &value) == VK_SUCCESS &&
                value < s.signal_val[0]) {
                NoteLifeFault(FaultResetPending, h, l.ran_submit, s.signal_val[0] - value);
            }
        }
    }
    ++l.gen;
    l.depth = 0;
}
/// Where a list's end is replayed (CmdBuf::end).
inline void ListEnded(VkCommandBuffer cmd) noexcept {
    const u64 h = Handle64(cmd);
    std::scoped_lock lock{life_mutex};
    ListLife& l = life[h];
    if (l.depth != 0) NoteLifeFault(FaultEndInPass, h, l.gen, u64(l.depth));
    l.ended = l.gen;
}
/// Where a list is run in another command buffer (executeCommands replayed).
inline void ListRun(VkCommandBuffer list, VkCommandBuffer into) noexcept {
    const u64 h = Handle64(list);
    std::scoped_lock lock{life_mutex};
    life_runs.fetch_add(1, std::memory_order_relaxed);
    ListLife& l = life[h];
    if (l.gen == 0) {
        NoteLifeFault(FaultRunUntracked, h);
    } else {
        if (l.ended != l.gen) NoteLifeFault(FaultRunUnended, h, l.gen, l.ended);
        if (l.ran == l.gen) NoteLifeFault(FaultRunTwice, h, l.gen, l.ran_submit);
        if (l.depth != 0) NoteLifeFault(FaultRunListOpen, h, l.gen, u64(l.depth));
    }
    if (const auto it = life.find(Handle64(into)); it != life.end() && it->second.depth != 0) {
        NoteLifeFault(FaultRunInPass, Handle64(into), h, u64(it->second.depth));
    }
    l.ran = l.gen;
    l.ran_submit = sealed.load(std::memory_order_relaxed) + 1;
}
/// A pass begin or end replayed (from the command records: the full book only).
inline void LifePass(VkCommandBuffer cmd, bool begin) noexcept {
    const u64 h = Handle64(cmd);
    std::scoped_lock lock{life_mutex};
    ListLife& l = life[h];
    if (begin) {
        if (l.depth != 0) NoteLifeFault(FaultBeginInPass, h, l.gen, u64(l.depth));
        l.depth = 1;
    } else {
        if (l.depth == 0) NoteLifeFault(FaultEndNoPass, h, l.gen);
        l.depth = 0;
    }
}

/// Where the command is replayed, before it: its number, its record kept, the checkpoint set.
inline void SetCommandCheckpoint(vk::CommandBuffer cmd, u64 serial) noexcept {
    const auto set = VULKAN_HPP_DEFAULT_DISPATCHER.vkCmdSetCheckpointNV;
    const bool marks = set && checkpoints.load(std::memory_order_relaxed); // free35: the stall book keeps records only
    if (!cmd || !notes) return;
    const u64 id = marker_next.fetch_add(1, std::memory_order_relaxed) + 1;
    CmdSlot& s = cmd_slots[id % CmdSlots];
    s.id.store(0, std::memory_order_relaxed);
    const NoteSlot& n = notes[serial % NoteSlots];
    if (n.serial.load(std::memory_order_acquire) == serial) {
        s.note = n.note;
    } else {
        s.note = {};
        s.note.where = 4; // its record was overwritten before its replay
        notes_overwritten.fetch_add(1, std::memory_order_relaxed);
    }
    s.list_owner = t_list_owner == ~0u ? 0 : t_list_owner + 1, s.list_first = t_list_first, s.list_last = t_list_last;
    s.serial = serial;
    s.submit = sealed.load(std::memory_order_relaxed) + 1; // FEAT-SGT-079 (free35): the sequencer's next seal
    s.id.store(id, std::memory_order_release);
    if (marks) set(static_cast<VkCommandBuffer>(cmd), reinterpret_cast<const void*>(uintptr_t(id)));
    // FEAT-SGT-079 (free56): the list's pass depth, and the locator's stamp before every Nth command.
    const VkCommandBuffer raw = static_cast<VkCommandBuffer>(cmd);
    if (list_checks.load(std::memory_order_relaxed) && (s.note.kind == CkPassBegin || s.note.kind == CkPassEnd) &&
        s.note.where != 4) {
        LifePass(raw, s.note.kind == CkPassBegin);
    }
    if (locator_on.load(std::memory_order_relaxed) && (s.note.where == 0 || s.note.where == 2)) {
        const bool in_list = s.note.where == 2 && t_list_owner != ~0u;
        const u32 list_no = on.load(std::memory_order_relaxed) ? current.notes : 0;
        // phase: 0 the primary's commands in a list's chunk (before its start stamp), 2 the list's, 4 the primary's
        // after the last list
        const u32 phase = in_list ? 2 : t_list_owner != ~0u ? 0 : 4;
        const u64 key = u64(list_no) << 8 | phase;
        if (key != t_loc_list_key) t_loc_list_key = key, t_loc_n = 0;
        ++t_loc_n;
        if ((t_loc_n - 1) % LocatorEvery() == 0) {
            LocStamp(raw, LocCommand, id, s.list_owner, s.list_first, s.list_last, list_no, phase, t_loc_n);
        }
    }
}
inline std::string CommandText(u64 id, const CmdSlot& s) {
    const CmdNote& n = s.note;
    static constexpr const char* kWhere[5] = {"the session's list", "an upload buffer", "a recorder's list", "direct",
                                              "(record overwritten before its replay)"};
    std::string args;
    for (u32 i = 0; i < n.a.size(); ++i) args += fmt::format("{}{:#x}", i ? ", " : "", n.a[i]);
    std::string text = fmt::format("#{} {} = {}; recorded by owner {} job {} into {}; replayed in {}", id,
                                   kCmdKind[std::min<u32>(n.kind, CkKinds - 1)], args, n.owner == ~0u ? -1 : int(n.owner),
                                   n.job, kWhere[std::min<u32>(n.where, 4)],
                                   s.list_owner == 0 ? std::string{"no list the sequencer picked"}
                                                     : fmt::format("owner {}'s list jobs {}-{}", s.list_owner - 1,
                                                                     s.list_first, s.list_last));
    if (n.kind <= CkDispatchIndirect) {
        text += fmt::format(" | pipeline {:#x} programs {:#x} / {:#x} | null storage descriptors written for it {}, "
                            "null storage bindings the shader writes {}",
                            n.pipe, n.stage0, n.stage1, n.null_storage, n.null_written);
    }
    if (n.kind == CkCopyBufferToImage) { // free25c
        const CopyNote& c = n.copy;
        const CopyRegions& r = c.regions;
        text += fmt::format(" | regions {}: first mip {} layers {}+{} extent {}x{}x{}, last mip {} layers {} extent "
                            "{}x{}x{} buffer offset {:#x}",
                            r.count, r.first_mip, r.first_layer, r.first_layers, r.first_w, r.first_h, r.first_d,
                            r.last_mip, r.last_layers, r.last_w, r.last_h, r.last_d, r.last_offset);
        static constexpr const char* kFrom[3] = {"not known (a recorder's upload)", "an S7 ticket at its taker's point",
                                                 "an S7 ticket at a later user's point"};
        text += fmt::format(" | from {}", kFrom[std::min<u32>(c.from, 2)]);
        if (c.from != 0) {
            text += fmt::format(" (ticket job {} upload {}): image {}x{}x{} mips {} layers {} format {} made by job {}, "
                                "given up by its entry before the settle {}; source {} bytes{}",
                                c.ticket_job, c.ticket_gen, c.img_w, c.img_h, c.img_d, c.img_mips, c.img_layers,
                                c.img_format, c.made_job, c.given_up ? "yes (held by the ticket)" : "no", c.src_size,
                                c.untiled ? " (snapshot; the copy reads the untile scratch)" : "");
        }
    }
    if (n.kind <= CkDrawIndexedIndirectCount) {
        text += fmt::format(" | index buffer {:#x} + {:#x} ({}), guest indices at {:#x} {:#x} bytes | vertex binds {}: "
                            "{:#x} + {:#x}, {:#x} + {:#x}",
                            n.index_buffer, n.index_offset, n.index_type == 0 ? "16-bit" : "32-bit", n.index_guest,
                            n.index_bytes, n.vertex_count, n.vertex_buffer[0], n.vertex_offset[0], n.vertex_buffer[1],
                            n.vertex_offset[1]);
    }
    // FEAT-SGT-079 (free25d): a pass begin's attachments, and an image a command writes, as the handle check
    // knows them now (read at the dump: given up or destroyed since its replay shows here).
    if (n.kind == CkPassBegin) {
        const PassNote* p = passes ? &passes[s.serial % PassSlots] : nullptr;
        if (p && s.serial != 0 && p->serial.load(std::memory_order_acquire) == s.serial) {
            text += fmt::format(" | {}x{}, {} colour, loads that clear as recorded {:#x}, as replayed {}{}", p->width,
                                p->height, p->colors, p->ops_record,
                                (p->ops_replay >> 31) ? fmt::format("{:#x}", p->ops_replay & 0x3ff) : std::string{"-"},
                                p->decided_later ? " (clears the sequencer decides)" : "");
            static constexpr const char* kSlot[3] = {"colour 0", "colour 1", "depth/stencil"};
            for (u32 i = 0; i < 3; ++i) {
                if (p->views[i] == 0) continue;
                text += fmt::format(" | {} view {:#x} layout {}: {}", kSlot[i], p->views[i], p->layouts[i],
                                    HandleState(p->views[i], Native::DeadHandles::DeadView));
            }
        } else {
            text += " | attachments' record overwritten or not kept";
        }
    }
    if (n.kind == CkBarrier) { // a layout change (an S6 init among them) writes the image
        for (u32 i = 3; i < 5; ++i) {
            if (n.a[i] != 0) {
                text += fmt::format(" | barrier image {:#x}: {}", n.a[i], HandleState(n.a[i], Native::DeadHandles::DeadImage));
            }
        }
    }
    const u64 written_image = n.kind == CkClearColor || n.kind == CkClearDepth ? n.a[0]
                              : n.kind == CkCopyBufferToImage || n.kind == CkCopyImage || n.kind == CkResolve ||
                                        n.kind == CkBlit
                                  ? n.a[1]
                                  : 0;
    if (written_image != 0) {
        text += fmt::format(" | image written {:#x}: {}", written_image,
                            HandleState(written_image, Native::DeadHandles::DeadImage));
    }
    return text;
}

inline std::string Tags(u32 tags) {
    std::string t;
    static constexpr const char* kTag[6] = {"WHOLLY BEFORE", "holding the last job", "raised", "HUD",
                                            "closed run", "mark short"};
    for (u32 i = 0; i < 6; ++i) {
        if (tags & (1u << i)) t += fmt::format("{}{}", t.empty() ? "" : "+", kTag[i]);
    }
    return t.empty() ? std::string{"in order"} : t;
}

/// Once, after the device was lost (Instance::LogDeviceFault).
inline void Dump(VkQueue queue) {
    if (on.load(std::memory_order_relaxed)) {
        static constexpr const char* kHow[5] = {"by key", "by mark", "closed run", "after 50 ms", "publish order"};
        const u64 n = sealed.load(std::memory_order_acquire);
        LOG_CRITICAL(Render_Vulkan,
                     "FEAT-SGT-079 free15 lost book: the last {} submits, newest first (the one that reported "
                     "the loss is not necessarily the one that faulted: each still in flight is a candidate; "
                     "'GPU done' is the tick known done when it was sealed). Read while the sequencer may still "
                     "run: a racing entry may be torn.",
                     std::min<u64>(n, DumpShown));
        for (u64 back = 0; back < DumpShown && back < n; ++back) {
            const Submit& s = ring[(n - 1 - back) % Ring];
            std::string counts;
            for (u32 i = 0; i < CountN; ++i) {
                if (s.n[i] != 0) counts += fmt::format("{}{} {}", counts.empty() ? "" : ", ", kCount[i], s.n[i]);
            }
            std::string lists;
            for (u32 i = 0; i < std::min<u32>(s.notes, u32(s.list.size())); ++i) {
                const ListNote& l = s.list[i];
                lists += fmt::format("{}[owner {} jobs {}-{} key {} {} {}]", lists.empty() ? "" : " ", l.info >> 24,
                                     l.first, l.last, l.key, kHow[std::min<u32>(l.info & 0xff, 4)],
                                     Tags((l.info >> 8) & 0xffff));
            }
            // Whether its jobs hold one that took (or set late) a clear-pending decided out of order.
            std::string late_here;
            for (const auto& e : late) {
                const u32 kind = e.kind.load(std::memory_order_acquire);
                const u64 job = e.job.load(std::memory_order_relaxed);
                if (kind == 0 || job == 0 || s.job_lo == 0 || job < s.job_lo || job > s.job_hi) continue;
                late_here += fmt::format("{}{} key {:#x} at job {}", late_here.empty() ? "" : ", ",
                                         kind == 2 ? "TOOK an out-of-order clear-pending" : "set one late",
                                         e.key.load(std::memory_order_relaxed), job);
            }
            // FEAT-SGT-079 (free18): the pipelines compiled since the submit before (the last 8 of them).
            std::string made;
            const u64 cn = compiled_n.load(std::memory_order_acquire);
            for (u64 i = std::max(s.compiled_from, s.compiled_to >= 8 ? s.compiled_to - 8 : 0); i < s.compiled_to; ++i) {
                if (cn > i + compiled.size()) continue; // overwritten since
                made += fmt::format("{}{} {:#x}", made.empty() ? "" : ", ",
                                    compiled_compute[i % compiled.size()].load(std::memory_order_relaxed) ? "compute" : "graphics",
                                    compiled[i % compiled.size()].load(std::memory_order_relaxed));
            }
            LOG_CRITICAL(Render_Vulkan, "FEAT-SGT-079 free18 lost book: submit -{} (#{}): level switch in it {}; "
                                        "pipelines compiled since the submit before {}: {}",
                         back, s.serial, s.switched ? "YES" : "no", s.compiled_to - s.compiled_from,
                         made.empty() ? "none" : made);
            LOG_CRITICAL(Render_Vulkan,
                         "FEAT-SGT-079 free15 lost book: submit -{} (#{}) {} tick {} (GPU done {}): jobs {}-{}, owners "
                         "{:#x}, level {}; out-of-order clear-pending in its job range: {}; {} lists ({} shown: {}); {}",
                         back, s.serial, s.split ? "split" : "real", s.tick, s.gpu_done, s.job_lo, s.job_hi, s.owners,
                         s.level, late_here.empty() ? "none" : late_here, s.notes,
                         std::min<u32>(s.notes, u32(s.list.size())), lists.empty() ? "none" : lists,
                         counts.empty() ? "no counts" : counts);
        }
        for (u64 i = 0; i < late.size() && i < late_n.load(std::memory_order_relaxed); ++i) {
            const LateEvent& e = late[i];
            LOG_CRITICAL(Render_Vulkan,
                         "FEAT-SGT-079 free15 lost book: clear-pending event {}: key {:#x} job {}{}",
                         e.kind.load(std::memory_order_acquire) == 2 ? "taken" : "decided late",
                         e.key.load(std::memory_order_relaxed), e.job.load(std::memory_order_relaxed),
                         e.kind.load(std::memory_order_relaxed) == 1
                             ? fmt::format(" (a higher job {} decided it first)", e.other.load(std::memory_order_relaxed))
                             : std::string{});
        }
        // What is open now (not sealed: the next submit's).
        LOG_CRITICAL(Render_Vulkan, "FEAT-SGT-079 free15 lost book: open since the last seal: {} lists, jobs {}-{}",
                     current.notes, current.job_lo, current.job_hi);
    }
    if (!checkpoints.load(std::memory_order_relaxed)) return;
    const auto get = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetQueueCheckpointDataNV;
    if (!get || !queue) {
        LOG_CRITICAL(Render_Vulkan, "FEAT-SGT-079 free15 checkpoints: vkGetQueueCheckpointDataNV unavailable");
        return;
    }
    u32 count = 0;
    get(queue, &count, nullptr);
    if (count == 0 || count > 256) {
        LOG_CRITICAL(Render_Vulkan, "FEAT-SGT-079 free15 checkpoints: the driver gave {} (recorded {})", count,
                     marker_next.load(std::memory_order_relaxed));
        return;
    }
    std::vector<VkCheckpointDataNV> data(count);
    for (auto& d : data) d.sType = VK_STRUCTURE_TYPE_CHECKPOINT_DATA_NV;
    get(queue, &count, data.data());
    for (u32 i = 0; i < count && i < data.size(); ++i) {
        const u64 id = u64(uintptr_t(data[i].pCheckpointMarker));
        const Marker& m = markers[id % MarkerSlots];
        if (id != 0 && m.id.load(std::memory_order_acquire) == id) {
            const u64 info = m.info.load(std::memory_order_relaxed);
            LOG_CRITICAL(Render_Vulkan,
                         "FEAT-SGT-079 free15 checkpoint: stage {:#x} reached #{}: {} owner {}'s list jobs {}-{} "
                         "(lost book submit #{}); latest recorded #{}",
                         u32(data[i].stage), id, (info & 1) ? "after" : "before", (info >> 1) & 0x7f,
                         m.first.load(std::memory_order_relaxed), m.last.load(std::memory_order_relaxed), info >> 8,
                         marker_next.load(std::memory_order_relaxed));
            // FEAT-SGT-079 (free25): the list's commands with a checkpoint (numbered before its "before"
            // marker: they are given theirs where the list is replayed, which is before it is run).
            if ((info & 1) == 0) {
                const u32 owner = u32((info >> 1) & 0x7f);
                const u64 first = m.first.load(std::memory_order_relaxed), last = m.last.load(std::memory_order_relaxed);
                std::vector<u64> ids;
                for (const CmdSlot& s : cmd_slots) {
                    const u64 at = s.id.load(std::memory_order_acquire);
                    if (at != 0 && s.list_owner == owner + 1 && s.list_first == first && s.list_last == last) ids.push_back(at);
                }
                std::ranges::sort(ids);
                // Its own commands (a recorder's list) and (free25d) what the sequencer recorded into it as it replayed
                // it ("direct": its init and settle points, which run after the marker too); the session's and
                // uploads ran before the marker.
                std::erase_if(ids, [](u64 at) {
                    const u32 where = cmd_slots[at % CmdSlots].note.where;
                    return where != 2 && where != 3;
                });
                std::array<u32, CkKinds> by_kind{};
                for (const u64 at : ids) ++by_kind[std::min<u32>(cmd_slots[at % CmdSlots].note.kind, CkKinds - 1)];
                std::string kinds;
                for (u32 k = 0; k < CkKinds; ++k) {
                    if (by_kind[k] != 0) kinds += fmt::format("{}{} {}", kinds.empty() ? "" : ", ", by_kind[k], kCmdKind[k]);
                }
                LOG_CRITICAL(Render_Vulkan, "FEAT-SGT-079 free25 checkpoint: that list holds {} commands with a "
                                            "checkpoint (kept), none reached at this stage: {}",
                             ids.size(), kinds.empty() ? "none kept" : kinds);
                // The first 12, then every command that writes memory other than through a pass (dispatches,
                // copies, fills, updates, clears, resolves, blits, query copies) and every draw with a null
                // storage binding its shader writes (128 at most).
                u32 shown = 0;
                for (u64 k = 0; k < ids.size() && shown < 140; ++k) {
                    const CmdSlot& s = cmd_slots[ids[k] % CmdSlots];
                    const u32 kind = s.note.kind;
                    const bool writes = (kind >= CkDispatch && kind <= CkUpdate) || kind == CkQueryCopy;
                    // free25d: and every pass begin (its attachments) and what the sequencer recorded into the list
                    if (k < 12 || writes || kind == CkPassBegin || s.note.where == 3 ||
                        (kind <= CkDrawIndexedIndirectCount && s.note.null_written != 0)) {
                        LOG_CRITICAL(Render_Vulkan, "FEAT-SGT-079 free25   {}", CommandText(ids[k], s));
                        ++shown;
                    }
                }
            }
        } else if (id != 0 && cmd_slots[id % CmdSlots].id.load(std::memory_order_acquire) == id) {
            // FEAT-SGT-079 (free25): a command's checkpoint: the GPU reached the point before it at this stage.
            // The fault is in it or in a later one; between two checkpoints run commands with none (binds,
            // push constants, descriptor writes, dynamic state).
            const CmdSlot& s = cmd_slots[id % CmdSlots];
            LOG_CRITICAL(Render_Vulkan, "FEAT-SGT-079 free25 checkpoint: stage {:#x} reached command {}; latest recorded #{} "
                         "(free25b: records overwritten before their replay {})",
                         u32(data[i].stage), CommandText(id, s), marker_next.load(std::memory_order_relaxed),
                         notes_overwritten.load(std::memory_order_relaxed));
            u32 shown = 0;
            for (u64 next = id + 1; next < id + CmdSlots && next <= marker_next.load(std::memory_order_relaxed) && shown < 16;
                 ++next) {
                const CmdSlot& t = cmd_slots[next % CmdSlots];
                if (t.id.load(std::memory_order_acquire) != next || t.list_owner != s.list_owner ||
                    t.list_first != s.list_first || t.list_last != s.list_last || t.note.where != s.note.where) {
                    continue;
                }
                LOG_CRITICAL(Render_Vulkan, "FEAT-SGT-079 free25   then {}", CommandText(next, t));
                ++shown;
            }
        } else {
            LOG_CRITICAL(Render_Vulkan, "FEAT-SGT-079 free15 checkpoint: stage {:#x} reached #{} (slot reused)",
                         u32(data[i].stage), id);
        }
    }
}

/// FEAT-SGT-079 (free35, SHADGT_STALL_BOOK=1): once, when the present watchdog gives up on a GPU wait. Each kept
/// submit's waits and signals against the semaphores' values now (a wait not met holds its batch and every batch
/// after it in the queue), then the last draws and dispatches replayed into the two oldest unfinished submits (their
/// vertex, index and instance counts, and the indirect ones' buffers). Read while the sequencer may still run.
inline void StallDump(VkDevice device) {
    if (!StallBookRequested()) return;
    static std::atomic<bool> once{false};
    if (once.exchange(true)) return;
    const auto get = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetSemaphoreCounterValue
                         ? VULKAN_HPP_DEFAULT_DISPATCHER.vkGetSemaphoreCounterValue
                         : VULKAN_HPP_DEFAULT_DISPATCHER.vkGetSemaphoreCounterValueKHR;
    const auto now_of = [&](u64 sem, u64& value) {
        value = 0;
        if (!get || !device || sem == 0) return false;
        return get(device, reinterpret_cast<VkSemaphore>(uintptr_t(sem)), &value) == VK_SUCCESS;
    };
    const u64 n = sealed.load(std::memory_order_acquire);
    LOG_CRITICAL(Render_Vulkan, "FEAT-SGT-079 free35 stall book: the last {} submits, oldest first, their semaphores "
                                "against the values now (a wait NOT MET holds its batch and every later one)",
                 std::min<u64>(n, Ring));
    std::vector<u64> unfinished; // serials, oldest first
    for (u64 back = std::min<u64>(n, Ring); back-- > 0;) {
        const Submit& s = ring[(n - 1 - back) % Ring];
        std::string waits, signals;
        bool done = s.signals != 0;
        for (u32 i = 0; i < s.waits && i < 4; ++i) {
            u64 now = 0;
            const bool read = now_of(s.wait_sem[i], now);
            waits += fmt::format("{}{} {:#x} awaits {} now {} {}", waits.empty() ? "" : "; ", SemaphoreName(s.wait_sem[i]),
                                 s.wait_sem[i], s.wait_val[i], read ? fmt::format("{}", now) : std::string{"unread"},
                                 !read ? "" : now >= s.wait_val[i] ? "(met)" : "(NOT MET)");
        }
        for (u32 i = 0; i < s.signals && i < 4; ++i) {
            u64 now = 0;
            const bool read = now_of(s.signal_sem[i], now);
            done &= read && now >= s.signal_val[i];
            signals += fmt::format("{}{} {:#x} to {} now {} {}", signals.empty() ? "" : "; ",
                                   SemaphoreName(s.signal_sem[i]), s.signal_sem[i], s.signal_val[i],
                                   read ? fmt::format("{}", now) : std::string{"unread"},
                                   !read ? "" : now >= s.signal_val[i] ? "(signalled)" : "(NOT SIGNALLED)");
        }
        if (!done && s.signals != 0) unfinished.push_back(s.serial);
        if (!done && s.signals != 0 && back + 1 == std::min<u64>(n, Ring) && n > Ring) {
            LOG_CRITICAL(Render_Vulkan, "FEAT-SGT-079 free35 stall book: the oldest kept submit is unfinished: older ones "
                                        "are off the book (the blocking one may be among them)");
        }
        // free53: whether vkQueueSubmit returned for it, its result and thread (a failed submit queues nothing).
        const bool queued = s.queued.load(std::memory_order_acquire) != 0;
        const std::string call =
            queued ? fmt::format("queued: call returned {} ({}) on thread {} after {} us", s.result.load(std::memory_order_relaxed),
                                 s.result.load(std::memory_order_relaxed) == 0 ? "success" : "FAILED: nothing queued",
                                 s.thread.load(std::memory_order_relaxed), s.call_ns.load(std::memory_order_relaxed) / 1000)
                   : std::string{"queued: NO RETURN NOTED (the call not made or not returned)"};
        LOG_CRITICAL(Render_Vulkan, "FEAT-SGT-079 free35 stall book: submit #{} {} tick {} jobs {}-{} level {}, {}: waits [{}] "
                                    "signals [{}]; {}; free55: queue order {}",
                     s.serial, s.split ? "split" : "real", s.tick, s.job_lo, s.job_hi, s.level,
                     done ? "done" : s.signals == 0 ? "signals nothing (done unknown)" : "UNFINISHED",
                     waits.empty() ? "none" : waits, signals.empty() ? "none" : signals, call,
                     s.qseq.load(std::memory_order_relaxed));
    }
    // FEAT-SGT-079 (free55): the queue operations outside the scheduler's submits (sparse binds and unbinds, the
    // overlay's submit, presents), the last 32, in queue order, each with the scheduler submit queued just before it.
    {
        std::vector<const QueueOp*> ops;
        for (const QueueOp& op : queue_ops) {
            if (op.id.load(std::memory_order_acquire) != 0) ops.push_back(&op);
        }
        std::ranges::sort(ops, [](const QueueOp* x, const QueueOp* y) { return x->seq < y->seq; });
        const u64 first_kept = n > Ring ? n - Ring + 1 : 1;
        LOG_CRITICAL(Render_Vulkan, "FEAT-SGT-079 free55 stall book: {} queue operations outside the scheduler's submits "
                                    "kept{}",
                     ops.size(), ops.empty() ? " (none since the start)" : ", in queue order:");
        const u64 now_ns = NowNsBook();
        for (const QueueOp* op : ops) {
            std::string waits, signals;
            for (u32 i = 0; i < op->waits; ++i) {
                u64 now = 0;
                const bool timeline = op->wait_val[i] != 0;
                const bool read = timeline && now_of(op->wait_sem[i], now);
                waits += fmt::format("{}{} {:#x} {}", waits.empty() ? "" : "; ", SemaphoreName(op->wait_sem[i]),
                                     op->wait_sem[i],
                                     !timeline ? std::string{"(binary: unread)"}
                                     : !read   ? fmt::format("awaits {} now unread", op->wait_val[i])
                                               : fmt::format("awaits {} now {} {}", op->wait_val[i], now,
                                                             now >= op->wait_val[i] ? "(met)" : "(NOT MET)"));
            }
            for (u32 i = 0; i < op->signals; ++i) {
                u64 now = 0;
                const bool timeline = op->signal_val[i] != 0;
                const bool read = timeline && now_of(op->signal_sem[i], now);
                signals += fmt::format("{}{} {:#x} {}", signals.empty() ? "" : "; ", SemaphoreName(op->signal_sem[i]),
                                       op->signal_sem[i],
                                       !timeline ? std::string{"(binary)"}
                                       : !read   ? fmt::format("to {} now unread", op->signal_val[i])
                                                 : fmt::format("to {} now {} {}", op->signal_val[i], now,
                                                               now >= op->signal_val[i] ? "(signalled)" : "(NOT SIGNALLED)"));
            }
            const u32 fence_state = op->fence_state.load(std::memory_order_acquire);
            const std::string fence =
                op->fence == 0 ? std::string{"no fence"}
                : fence_state == 2
                    ? fmt::format("fence wait returned {} after {} ms", op->fence_result.load(std::memory_order_relaxed),
                                  op->fence_wait_ns.load(std::memory_order_relaxed) / 1000000)
                : fence_state == 1 ? fmt::format("fence wait NOT RETURNED (its thread waits, {} ms so far)",
                                                 now_ns > op->ns ? (now_ns - op->ns) / 1000000 : 0)
                                   : std::string{"fence not waited yet"};
            LOG_CRITICAL(Render_Vulkan,
                         "FEAT-SGT-079 free55 stall book: queue order {}: {} ({} bind infos) on queue {:#x}, after "
                         "submit #{}{}, {} ms ago, thread {}, call returned {} ({}): waits [{}] signals [{}]; {}",
                         op->seq, kQueueOpNames[op->kind < OpKinds ? op->kind : 0], op->binds, op->queue, op->after,
                         op->after != 0 && op->after < first_kept ? " (off the book)" : "",
                         now_ns > op->ns ? (now_ns - op->ns) / 1000000 : 0, op->thread, op->result,
                         op->result == 0 ? "success" : "FAILED: nothing queued", waits.empty() ? "none" : waits,
                         signals.empty() ? "none" : signals, fence);
        }
    }
    if (const u32 holder = submit_holder.load(std::memory_order_acquire); holder != 0) {
        const u64 since = submit_holder_since_ns.load(std::memory_order_relaxed);
        const u64 now_ns = u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now().time_since_epoch()).count());
        LOG_CRITICAL(Render_Vulkan, "FEAT-SGT-079 free53 stall book: submit_mutex held by thread {} for {} ms", holder,
                     now_ns > since ? (now_ns - since) / 1000000 : 0);
    } else {
        LOG_CRITICAL(Render_Vulkan, "FEAT-SGT-079 free53 stall book: submit_mutex free");
    }
    // FEAT-SGT-079 (free54): per unfinished submit (the oldest two), its counts of indirect and large commands and the
    // large draws and dispatches (size watch) recorded for its jobs, largest first.
    for (size_t k = 0; k < unfinished.size() && k < 2 && size_watch.load(std::memory_order_relaxed); ++k) {
        const u64 serial = unfinished[k];
        const Submit& s = ring[(serial - 1) % Ring];
        if (s.serial != serial) continue;
        struct Found {
            u64 size, job, pipeline;
            u32 kind, owner;
            std::array<u64, 3> a;
        };
        std::vector<Found> found;
        for (const LargeCmd& c : large_cmds) {
            if (c.id.load(std::memory_order_acquire) == 0) continue;
            if (c.job != 0 && c.job >= s.job_lo && c.job <= s.job_hi) {
                found.push_back({c.size, c.job, c.pipeline, c.kind, c.owner, c.a});
            }
        }
        std::ranges::sort(found, [](const Found& x, const Found& y) { return x.size > y.size; });
        std::string text;
        for (size_t i = 0; i < found.size() && i < 8; ++i) {
            const Found& f = found[i];
            text += fmt::format("{}[{} {} x {} x {} = {}, job {}, owner {}, pipeline {:#x}]", text.empty() ? "" : " ",
                                f.kind == 0 ? "draw" : "dispatch", f.a[0], f.a[1], f.a[2], f.size, f.job, f.owner,
                                f.pipeline);
        }
        LOG_CRITICAL(Render_Vulkan,
                     "FEAT-SGT-079 free54 stall book: unfinished submit #{} jobs {}-{}: indirect draws and dispatches "
                     "{} and large ones {} (counted at record, taken at the seal), large commands of its jobs kept "
                     "{}: {}",
                     serial, s.job_lo, s.job_hi, s.n[IndirectDraws], s.n[LargeCmds], found.size(),
                     text.empty() ? std::string{"none (no draw of 4M vertices x instances, no dispatch of 1M groups)"}
                                  : text);
    }
    if (list_checks.load(std::memory_order_relaxed)) { // FEAT-SGT-079 (free56): the list life checks
        std::string faults;
        for (u32 f = 0; f < LifeFaults; ++f) {
            faults += fmt::format("{}{} {}", f ? "; " : "", kLifeFault[f], life_faults[f].load(std::memory_order_relaxed));
        }
        LOG_CRITICAL(Render_Vulkan, "FEAT-SGT-079 free56 stall book: list life since the start: {} begins, {} runs; {}{}",
                     life_begins.load(std::memory_order_relaxed), life_runs.load(std::memory_order_relaxed), faults,
                     records.load(std::memory_order_relaxed) ? ""
                                                             : " (pass checks off: they need the full book, SHADGT_STALL_BOOK=1)");
    }
    if (!records.load(std::memory_order_relaxed) || !notes) return;
    for (size_t k = 0; k < unfinished.size() && k < 2; ++k) {
        const u64 serial = unfinished[k];
        std::vector<u64> ids;
        for (const CmdSlot& slot : cmd_slots) {
            const u64 at = slot.id.load(std::memory_order_acquire);
            if (at != 0 && slot.submit == serial && slot.note.kind <= CkDispatchIndirect) ids.push_back(at);
        }
        std::ranges::sort(ids);
        LOG_CRITICAL(Render_Vulkan, "FEAT-SGT-079 free35 stall book: unfinished submit #{}: {} draws and dispatches kept, "
                                    "the last {}:",
                     serial, ids.size(), std::min<size_t>(ids.size(), 24));
        for (size_t i = ids.size() > 24 ? ids.size() - 24 : 0; i < ids.size(); ++i) {
            LOG_CRITICAL(Render_Vulkan, "FEAT-SGT-079 free35   {}", CommandText(ids[i], cmd_slots[ids[i] % CmdSlots]));
        }
    }
    // FEAT-SGT-079 (free56, SHADGT_STALL_LOCATOR): how far the GPU got in the oldest unfinished submits.
    if (!locator_on.load(std::memory_order_acquire) || !loc_slots) return;
    locator_frozen.store(true, std::memory_order_release);
    const auto get_results = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetQueryPoolResults;
    const auto stamp_text = [](const LocSlot& s) {
        static constexpr const char* kKind[3] = {"before command", "before running list", "after running list"};
        return fmt::format("{} {} of list {} of the batch ({}), stamp order {:#x}", kKind[std::min<u32>(s.kind, 2)],
                           s.cmd_n, s.list_no,
                           s.owner == 0 ? std::string{"the primary, no list"}
                                        : fmt::format("owner {}, jobs {}-{}", s.owner - 1, s.first, s.last),
                           s.order);
    };
    // The first draw or dispatch replayed at or after record `from` into submit `serial` (its pipeline and programs).
    const auto work_after = [](u64 from, u64 serial) {
        u64 best = 0;
        for (const CmdSlot& slot : cmd_slots) {
            const u64 at = slot.id.load(std::memory_order_acquire);
            if (at >= from && slot.submit == serial && slot.note.kind <= CkDispatchIndirect && (best == 0 || at < best)) {
                best = at;
            }
        }
        return best ? CommandText(best, cmd_slots[best % CmdSlots])
                    : std::string{"none kept (off the 16384-record ring or none after it)"};
    };
    const auto available_now = [&](const LocSlot& s) {
        u64 data[2]{};
        const VkResult r = get_results ? get_results(device, loc_pool, u32(s.id.load() % LocSlots), 1, sizeof(data), data,
                                                     sizeof(data), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT)
                                       : VK_ERROR_UNKNOWN;
        return (r == VK_SUCCESS || r == VK_NOT_READY) && data[1] != 0;
    };
    // A submit's stamps by the command buffer they were written into: within one buffer the stamp numbers are the
    // GPU's order; across buffers only the list start and end stamps (in the primary) order them.
    const auto read_submit = [&](u64 serial, bool unfinished_one) {
        std::vector<const LocSlot*> stamps;
        for (u64 i = 0; i < LocSlots; ++i) {
            const LocSlot& s = loc_slots[i];
            if (s.id.load(std::memory_order_acquire) != 0 && s.submit == serial) stamps.push_back(&s);
        }
        std::ranges::sort(stamps, [](const LocSlot* x, const LocSlot* y) {
            return x->cb != y->cb ? x->cb < y->cb : x->id.load() < y->id.load();
        });
        u64 available = 0, buffers = 0, all = 0, none = 0, partly = 0, out_of_order = 0;
        std::vector<std::pair<const LocSlot*, const LocSlot*>> brackets; // (last available, first not) per partly one
        for (size_t i = 0; i < stamps.size();) {
            size_t end = i;
            while (end < stamps.size() && stamps[end]->cb == stamps[i]->cb) ++end;
            ++buffers;
            const LocSlot* last_done = nullptr;
            const LocSlot* first_not = nullptr;
            u64 here = 0;
            for (size_t j = i; j < end; ++j) {
                if (available_now(*stamps[j])) {
                    ++here;
                    if (first_not) ++out_of_order;
                    last_done = stamps[j];
                } else if (!first_not) {
                    first_not = stamps[j];
                }
            }
            available += here;
            if (here == end - i) ++all;
            else if (here == 0) ++none;
            else ++partly, brackets.push_back({last_done, first_not});
            i = end;
        }
        LOG_CRITICAL(Render_Vulkan, "FEAT-SGT-079 free56 stall book: {} submit #{}: {} locator stamps in {} command buffers, "
                                    "{} available; buffers all available {}, none {}, partly {}{} (stamps skipped since the "
                                    "start: {})",
                     unfinished_one ? "unfinished" : "control: done", serial, stamps.size(), buffers, available, all, none,
                     partly, out_of_order ? fmt::format(", {} available after one not", out_of_order) : std::string{},
                     loc_skipped.load(std::memory_order_relaxed));
        if (!unfinished_one) return;
        for (size_t b = 0; b < brackets.size() && b < 6; ++b) {
            const auto [done, not_done] = brackets[b];
            LOG_CRITICAL(Render_Vulkan, "FEAT-SGT-079 free56   command buffer {:#x}: the GPU got as far as {}; first not "
                                        "reached {}", done->cb, stamp_text(*done), stamp_text(*not_done));
            LOG_CRITICAL(Render_Vulkan, "FEAT-SGT-079 free56     the draw or dispatch after it: {}",
                         work_after(done->cmd, serial));
            // FEAT-SGT-079 (free57): the command at the last stamp reached itself, whatever its kind (a pass begin
            // prints its attachments and their handles' state now), and the one at the first stamp not reached.
            const auto own_text = [&](const LocSlot& at) {
                if (at.kind != LocCommand) return std::string{"a list's start or end stamp (no command)"};
                const CmdSlot& slot = cmd_slots[at.cmd % CmdSlots];
                return slot.id.load(std::memory_order_acquire) == at.cmd
                           ? CommandText(at.cmd, slot)
                           : std::string{"off the 16384-record ring"};
            };
            LOG_CRITICAL(Render_Vulkan, "FEAT-SGT-079 free57     the command at the last stamp reached: {}",
                         own_text(*done));
            LOG_CRITICAL(Render_Vulkan, "FEAT-SGT-079 free57     the command at the first stamp not reached: {}",
                         own_text(*not_done));
            // FEAT-SGT-079 (free58): a copy of query results there: each query's availability now, read without
            // waiting (VK_NOT_READY is an answer: not available). The first 64 of the copy's queries.
            const auto query_states = [&](const LocSlot& at, const char* which) {
                if (at.kind != LocCommand) return;
                const CmdSlot& slot = cmd_slots[at.cmd % CmdSlots];
                if (slot.id.load(std::memory_order_acquire) != at.cmd || slot.note.kind != CkQueryCopy) return;
                const auto pool = reinterpret_cast<VkQueryPool>(uintptr_t(slot.note.a[0]));
                const u64 first = slot.note.a[1], count = std::min<u64>(slot.note.a[2], 64);
                std::string text;
                u64 available = 0;
                for (u64 q = 0; q < count; ++q) {
                    u64 data[2]{};
                    const VkResult r = get_results && pool
                                           ? get_results(device, pool, u32(first + q), 1, sizeof(data), data, sizeof(data),
                                                         VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT)
                                           : VK_ERROR_UNKNOWN;
                    const bool ok = r == VK_SUCCESS || r == VK_NOT_READY;
                    available += ok && data[1] != 0;
                    text += fmt::format("{}{:#x} {}", q ? ", " : "", first + q,
                                        !ok ? fmt::format("not read ({})", int(r))
                                        : data[1] ? fmt::format("available ({} samples)", data[0])
                                                  : std::string{"NOT available"});
                }
                LOG_CRITICAL(Render_Vulkan, "FEAT-SGT-079 free58     queries of the copy at the {}: {} of {} available "
                                            "now: {}", which, available, count, text);
            };
            query_states(*done, "last stamp reached");
            query_states(*not_done, "first stamp not reached");
        }
    };
    u64 control = 0; // the newest submit known done: every stamp of it must read as available
    {
        const u64 n_now = sealed.load(std::memory_order_acquire);
        for (u64 back = 0; back < std::min<u64>(n_now, Ring); ++back) {
            const u64 serial = n_now - back;
            if (std::ranges::find(unfinished, serial) == unfinished.end() && SubmitKnownDone(serial)) {
                control = serial;
                break;
            }
        }
    }
    if (control) read_submit(control, false);
    for (size_t k = 0; k < unfinished.size() && k < 2; ++k) read_submit(unfinished[k], true);
}

} // namespace Vulkan::LostBook
