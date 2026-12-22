// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// FEAT-SGT-079 (SHADGT_RECORDER_B_LOCKTIME=1, test; off by default): where each recorder's wall
// time goes, to see what splitting the renderer's `mutex` could gain. Per recorder thread (any
// number, a slot each): waiting for its turn, waiting for `mutex`, holding it (the outermost hold
// of the recursive lock, split into coarse phases by the DIAG-SGT-023 scopes), the rest of its
// jobs, and waiting on its queue; the sequencer's busy and idle time; how long other threads
// (mapping changes, the rest) hold the lock and how long recorders waited behind each kind of
// holder; how long two or more recorders were in a job at once and a thread waited for the lock
// at all. Reported every 10 s as per-frame means. Counting changes nothing but this: when on, the
// lock is tried first, then taken as before. Off: one test of the switch (read once) per site, in
// Release too.

#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <thread>

#include "common/thread.h"

#if defined(_MSC_VER) || defined(__x86_64__) || defined(_M_X64)
#include <intrin.h>
#endif

namespace Native::LockTime {

/// Read at first use (as the other switches are), then a constant.
inline bool On() {
    // FEAT-SGT-079 (free30): the machinery (the recorder's job state, the free hold) runs with
    // SHADGT_RECORDER_B_FREE=2 or 3 as well; its clocks, counts and 10 s lines only with LOCKTIME=1 (Timed).
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_LOCKTIME");
        if (env && env[0] == '1') return true;
        const char* free = std::getenv("SHADGT_RECORDER_B_FREE");
        return free && (free[0] == '2' || free[0] == '3');
    }();
    return on;
}
/// FEAT-SGT-079 (free30): the clocks, per-draw counts, classifications and 10 s lines (SHADGT_RECORDER_B_LOCKTIME=1;
/// off by default). Nothing a draw decides reads them.
inline bool Timed() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_LOCKTIME");
        return env && env[0] == '1';
    }();
    return on;
}

/// Who holds or waits: a recorder, the sequencer, a mapping change (OnUnmap / OnNewMapping), other.
enum Kind : std::uint8_t { KindOther, KindRecorder, KindSequencer, KindMapping, Kinds };
/// Wall-time buckets of a thread with a slot.
enum Bucket : std::uint8_t {
    Turn,      ///< DrawPipe::WaitTurn (its spin, its wait and the mark spin)
    StopWait,  ///< TurnWork / TurnStop waits (SHADGT_RECORDER_B_STOP=1 only)
    Yield,     ///< YieldToMappingChanges (SHADGT_UNMAP_HANDOFF=1 only): before the lock
    InJob,     ///< inside a job's work (the lock waits and holds in it included)
    QueueWait, ///< looking for or waiting on the DrawPipe queue with nothing to run
    SeqIdle,   ///< the sequencer waiting for commands
    SeqBusy,   ///< the sequencer replaying commands
    Buckets
};
/// Where `mutex` was taken.
enum Site : std::uint8_t {
    SiteDraw,     ///< RecordDraw
    SiteDispatch, ///< DispatchDirect / DispatchIndirect
    SiteFill,     ///< FillBuffer / CopyBuffer / InlineWrite
    SiteMapping,  ///< OnUnmap / OnNewMapping
    SiteLists,    ///< ParkListEnd / ResolveParkedEnds / ExecuteList / Splice
    SiteOther,    ///< FindDisplay, MakeSecondContext, BeginAhead, SnapshotBelow, DumpFrame, teardown
    Sites
};
/// Coarse phases inside the hold, from the DIAG-SGT-023 scope sites (PhaseOf in ordered_timing.h).
enum Phase : std::uint8_t {
    PhaseMap,       ///< region and mirror maps: make, refresh, sort writes, mirrors, drops, imports,
                    ///< gathers, snapshots, region plans, unmaps
    PhasePicture,   ///< targets, image preparation and making, registry finds, source refreshes,
                    ///< rewrites, write notes, display finds
    PhasePipeline,  ///< pipeline lookup (and build, when it builds in place)
    PhaseBinding,   ///< the binding phase's own time, prepared commits, long-set upkeep
    PhaseEmit,      ///< the encode phase (render pass, state, descriptors, the draw), Begin,
                    ///< splices, fills and copies
    PhaseWriteback, ///< write-backs before, flushes, global barriers
    /// The binding phase split further (the binding phase's own time, less these, stays "binding"):
    PhaseBindStages,   ///< BindStagesStable: the shaders' buffers, textures and samplers (untagged part)
    PhaseBindVertices, ///< ResolveVertexBuffers and ResolveIndices (untagged part)
    PhaseBindPass,     ///< a draw's feedback, depth-snapshot and pass decisions up to the binding end
    PhaseBindPrepared, ///< CommitPrepared and CommitPreparedVertices: binds the job thread made ahead
    Phases,
    PhaseNone = 0xff ///< the draw or dispatch total: its own time counts as "other"
};

/// The stage lookups by how they were answered (SHADGT_RECORDER_B_LOCKTIME=1; FEAT-SGT-079 lookups
/// split). Timed ones (one in 16, inclusive of what they call) and counted-only outcomes.
enum Lookup : std::uint8_t {
    BufMemoHit,    ///< a shader buffer answered by the recorder's bind memo (PERF-SGT-457)
    BufNotEligible,///< not memo-eligible (written, special program, unbounded, ...): full path
    BufNoEntry,    ///< eligible, no entry for it: full path
    BufStale,      ///< an entry, but its generations, cut or size no longer hold: full path
    GuestFresh,    ///< GuestBuffer answered by the context's memo (OPT-003 / PERF-SGT-120)
    GuestStale,    ///< GuestBuffer: the memo had the range, but stale or dirty: full lookup
    GuestLookup,   ///< GuestBuffer: no memo entry for the range: full lookup
    TexNull,       ///< an empty T# bound empty, no lookup
    TexNoMemo,     ///< not memo-eligible (more than 4 bindings, ...): registry lookup
    TexMiss,       ///< memo slot holds another T# or its generation moved: registry lookup
    TexQuiet,      ///< memo hit, nothing pending on the picture: no picture work
    TexHitBusy,    ///< memo hit, picture work checked or done (rewrite, sources, uploads, twin)
    LoopBuffers,   ///< one BindBuffers call (a stage's buffers)
    LoopTextures,  ///< one BindTextures call (a stage's textures and samplers)
    BufRouteHit,   ///< answered by the route memo (SHADGT_BUFFER_MEMO_ROUTE): GuestBuffer still asked
    BufGuestCall,  ///< a shader buffer's GuestBuffer call (in the buffer lookups' time, both ways)
    BufDirect,     ///< outcome (counted only): read in place through the page table (D3)
    BufView,       ///< outcome: an imported view (read in place)
    BufGuest,      ///< outcome: GuestBuffer (region, mirror or in place)
    /// FEAT-SGT-079 (BUFMEMO): the no-entry lookups by how the full path bound them ...
    NoEntryCopy,   ///< GuestBuffer copying a small buffer (PERF-SGT-462)
    NoEntryMirror, ///< GuestBuffer for a mirrored read
    NoEntryGuest,  ///< GuestBuffer otherwise (a region, in place, a snapshot)
    NoEntryView,   ///< an imported view (stored: a first use, or its entry was replaced)
    NoEntryDirect, ///< the page table (D3)
    NoEntryNone,   ///< nothing bound through those (empty, failed)
    /// ... whether the same address and key were looked up before (any recorder), ...
    RepeatSameFrame, ///< earlier this frame
    RepeatLastSelf,  ///< last frame, by this thread
    RepeatLastOther, ///< last frame, by another thread
    RepeatOlder,     ///< two or more frames ago
    RepeatNever,     ///< not seen (or its shadow slot was taken)
    NoEntryPerFrame, ///< ... and those in GT7's per-frame memory or a listed in-place range
    /// The route memo's misses and stores (SHADGT_BUFFER_MEMO_ROUTE).
    RouteStaleEpoch, ///< an entry, but the generations or the cut moved
    RouteStaleCopy,  ///< an entry, but the small-copy decision or the menus' limit changed
    RouteStored,     ///< a route remembered
    RouteNoStore,    ///< GuestBuffer-bound but not remembered (a mirror was asked for, ...)
    RouteEvictLive,  ///< a route remembered over another current one
    ViewEvictLive,   ///< an imported-view entry stored over another current one
    RouteChecked,    ///< a route hit run the whole way instead, to compare (its own kind, not "no entry")
    ViewStaleSmall,  ///< an imported-view entry current but at or under the small-copy limit
    /// What the memos are validated by, seen moving by this thread between its eligible lookups.
    MovedBufferGeneration, ///< regions or mirrors made, merged or dropped, pages marked (OPT-003)
    MovedUnmapGeneration,  ///< unmaps and new mappings
    MovedViewEpoch,        ///< imported views made or dropped
    MovedCut,              ///< the end of GT7's per-frame memory
    Lookups
};
inline constexpr std::uint32_t kTimedLookups = BufDirect;

/// FEAT-SGT-079 (ordered1, same switch; counting only): what a recorder's job did that another
/// recorder or the sequencer could observe, or that must happen in job order. A bit per kind, set
/// at the site that does it (after its early returns), in a job only. Hard kinds first; from
/// OrdStamp on, shared writes that commute (a newer stamp wins, a table insert under its own lock).
enum OrderedBit : std::uint8_t {
    OrdRegion,        ///< a region made or taken out of the map
    OrdMirror,        ///< a mirror made or erased
    OrdGeneration,    ///< buffer_generation / buffer_hard_generation bumped
    OrdRegistry,      ///< a picture made or evicted, a registry change noted (its generation)
    OrdView,          ///< a view made (the entry's view list grows)
    OrdPipeline,      ///< a new pipeline key in the shared cache (graphics or compute)
    OrdSampler,       ///< a sampler made
    OrdPending,       ///< pending CPU writes sorted, pending mirrors taken to be made
    OrdWriteback,     ///< a write-back queued for the frame
    OrdPicture,       ///< picture state: rewrite, stencil clear, marked stale, rewrite seen
    OrdCopy,          ///< a copy, fill, update, clear, blit or resolve recorded
    OrdBarrier,       ///< a pipeline barrier recorded (layout changes are recorded as these)
    OrdGlobalBarrier, ///< GlobalBarrierWith (the stream's resource-recording serial moved)
    OrdTake,          ///< region or mirror pages taken: guest bytes written into them, dirty pages cleared
    OrdStamp,         ///< commutes: last-use stamps applied (HitApply, a registry find's hit)
    OrdSamplerBook,   ///< commutes: the sampler lookup line and epoch stamp (sampler memo miss)
    OrdSharedSet,     ///< commutes: a long-lived descriptor set put in the shared table
    OrdPictureCheck,  ///< commutes: a layer check's frame mark or posted check (LayersRewritten)
    OrdMirrorQueue,   ///< commutes: a range queued for a mirror (made later, in MakePendingMirrors)
    OrdBits
};
inline constexpr std::uint32_t kOrdHard = (1u << OrdStamp) - 1;
/// The hard kinds that are GPU work recorded into the job's own list (no book or picture change).
inline constexpr std::uint32_t kOrdRecorded = 1u << OrdCopy | 1u << OrdBarrier | 1u << OrdGlobalBarrier;
/// The job kinds, as bits (a job that ran none is "other", one that ran two "mixed").
enum JobKind : std::uint8_t { JobDraw, JobDispatchDirect, JobDispatchIndirect, JobFill, JobKindBits };
/// Report rows: the four kinds, other, mixed.
inline constexpr std::uint32_t kJobRows = JobKindBits + 2;
/// Classes: no bit, commuting bits only, any hard bit.
inline constexpr std::uint32_t kOrdClasses = 3;
/// LayersRewritten outcomes: read only, checked (frame mark or post), marked stale.
inline constexpr std::uint32_t kLayerOutcomes = 3;
/// Binding repeats against the previous push on the same recorder: buffer slots same / all,
/// image slots same / all, sets same / all / not comparable, pushes with every set the same / all,
/// compares timed (one in 64) / their ticks.
enum Repeat : std::uint8_t {
    RepBufSame, RepBufAll, RepImgSame, RepImgAll, RepSetSame, RepSetAll, RepSetNoKey,
    RepPushSame, RepPushAll, RepTimed, RepTicks, Repeats
};

/// The ordered1 counts of a slot (written by its thread only, as the rest).
struct OrderedCounts {
    using C = std::atomic<std::uint64_t>;
    std::array<C, kJobRows * kOrdClasses> jobs{}, ticks{}, net{}; ///< [row * 3 + class]
    std::array<C, kOrdClasses * Phases> phase{};                   ///< [class * Phases + phase]
    std::array<C, OrdBits> bit_jobs{}, bit_ticks{}, bit_events{}, emit_jobs{}, pipe_jobs{}, look_bit{};
    std::array<C, 64> scope_jobs{}; ///< jobs that entered each DIAG-SGT-023 site
    /// Lookups that did ordered work, by class [c * Lookups + kind]: 0 commuting only, 1 hard but
    /// recorded GPU work only (copies, barriers), 2 a book or picture change. Count, sampled ticks.
    std::array<C, 3 * Lookups> look_wrote{}, look_wrote_ticks{}, look_wrote_sampled{};
    std::array<C, kLayerOutcomes> layer{};
    std::array<C, Repeats> repeat{};
    /// Hard jobs whose hard kinds are recorded GPU work only (kOrdRecorded): count, ticks, net.
    std::array<C, 3> recorded_only{};
    C notes{0}; ///< counting operations (for the overhead estimate)
};

inline std::uint64_t Ticks() {
    return __rdtsc();
}

/// FEAT-SGT-079 (free19, at a configured FREE of 2 or 3): the hang report. A thread writes a where
/// word (what it does now: a wait or a hold, a detail, since when) into a slot of its own before
/// each lock take and wait the report knows of; a watchdog (StartHangWatch) reads the words racily
/// when no job has ended for 5 s and prints them once (stderr), so a hang names itself. Off (FREE 0
/// or 1): one test of a constant per site.
enum WhereAt : std::uint8_t {
    AtNone, AtJob, AtMutexWait, AtMutexHeld, AtFreeWait, AtFreeHeld, AtTurn, AtStopWait, AtYield,
    AtQueueWait, AtSeqIdle, AtSeqBusy, AtSeqFollow, AtPushWait, AtStageWait, AtBuildWait,
    AtLookupWait, AtLookupHeld, AtGateWait, AtTickWait, AtMapWait,
    AtSeqList, AtSubmit, AtSeqSpin, AtGcWait, AtGcDecode, AtFlip, AtPresentWait, AtGpuWait,
    AtRingSpace, // FEAT-SGT-079 (free25b)
    AtCount
};
inline constexpr std::array<const char*, AtCount> kWhereNames{
    "nothing known",
    "in a job",
    "waiting for `mutex` (detail: site)",
    "holding `mutex` (detail: site)",
    "a draw without `mutex` waiting for it (detail: cause << 8 | point)",
    "a draw holding `mutex` since its take point (detail: cause << 8 | point)",
    "waiting for its turn",
    "in a stop wait",
    "yielding to a mapping change",
    "waiting for work (its queue)",
    "the sequencer idle",
    "the sequencer replaying",
    "the sequencer waiting for an owner's list or mark",
    "waiting for ring space (Push; detail: queue)",
    "waiting for a stage item or the jobs (detail: site)",
    "waiting for a pipeline build (detail: low bits of its hash)",
    "waiting for the pipeline lookup lock (detail: site)",
    "holding the pipeline lookup lock (detail: site)",
    "waiting for the draws without `mutex` (gate)",
    "waiting for a submit tick",
    "waiting for buffer_map_mutex (detail: 1 exclusive, 2 shared)",
    // FEAT-SGT-079 (free20)
    "the sequencer replaying a list (detail: owner << 20 | its last job, low 20 bits)",
    "in the queue submit (vkQueueSubmit; detail: the submit's highest job, low 24 bits)",
    "the sequencer waiting for an ordered chunk (detail: its number, low 24 bits)",
    "the GC thread waiting for the game's submits",
    "the GC thread decoding the game's command buffers (detail: queue)",
    "presenting a flip",
    "waiting for a presented frame's fence (detail: site)",
    "waiting for GPU work (vkWaitSemaphores; detail: the tick, low 24 bits)",
    // FEAT-SGT-079 (free25b): CommandRing::WaitForSpace (the sequencer frees space only past what it replayed)
    "waiting for command ring space (detail: 1 holding `mutex` for a free draw, 0 otherwise)",
};
inline bool WhereOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_FREE");
        return Timed() && env && (env[0] == '2' || env[0] == '3'); // free30: the hang report is a diagnostic
    }();
    return on;
}
struct alignas(64) WhereSlot {
    std::atomic<std::uint32_t> word{0}; ///< WhereAt << 24 | detail
    std::atomic<std::uint64_t> since{0}; ///< Ticks() when written
    std::array<char, 48> name{};
    std::atomic<std::uint32_t> leaves{0}; ///< FEAT-SGT-079 (free26): the leaf locks the thread holds (LeafLock bits)
};
inline constexpr std::uint32_t kWhereSlots = 64;
inline std::array<WhereSlot, kWhereSlots> g_where{};
inline std::atomic<std::uint32_t> g_where_count{0};
inline thread_local WhereSlot* t_where = nullptr;
inline thread_local bool t_where_refused = false;
inline WhereSlot* WhereMine() {
    if (t_where || t_where_refused) return t_where;
    const std::uint32_t at = g_where_count.fetch_add(1, std::memory_order_relaxed);
    if (at >= kWhereSlots) {
        t_where_refused = true;
        return nullptr;
    }
    WhereSlot& w = g_where[at];
    const std::string name = Common::GetCurrentThreadName();
    std::snprintf(w.name.data(), w.name.size(), "%s", name.empty() ? "(unnamed)" : name.c_str());
    t_where = &w;
    return t_where;
}
/// Writes this thread's where word; returns the one before (0: none, or off).
inline std::uint32_t SetWhere(WhereAt at, std::uint32_t detail = 0) {
    if (!WhereOn()) return 0;
    WhereSlot* w = WhereMine();
    if (!w) return 0;
    const std::uint32_t before = w->word.load(std::memory_order_relaxed);
    w->word.store(std::uint32_t(at) << 24 | (detail & 0xffffff), std::memory_order_relaxed);
    w->since.store(Ticks(), std::memory_order_relaxed);
    return before;
}
/// Puts back a word SetWhere returned.
inline void RestoreWhere(std::uint32_t word) {
    if (!WhereOn() || !t_where) return;
    t_where->word.store(word, std::memory_order_relaxed);
    t_where->since.store(Ticks(), std::memory_order_relaxed);
}
/// The where word for a scope, the one before put back at its end.
class WhereScope {
public:
    explicit WhereScope(WhereAt at, std::uint32_t detail = 0) {
        if (!WhereOn()) return;
        on = true;
        before = SetWhere(at, detail);
    }
    ~WhereScope() {
        if (on) RestoreWhere(before);
    }
    WhereScope(const WhereScope&) = delete;
    WhereScope& operator=(const WhereScope&) = delete;

private:
    std::uint32_t before = 0;
    bool on = false;
};
/// FEAT-SGT-079 (free26, at a configured FREE of 2 or 3): a rule in code, not an audit. A draw without `mutex`
/// that goes to take it (a mark, a hard ordered bit, a site or a take point: FreeEscalate) must hold no leaf
/// lock: the holder of `mutex` may want that lock, and both stop (free25's lock-up: views_mutex). The leaf
/// locks a free draw can hold are marked by LeafHold beside their lock; a take that finds one held is counted
/// by (lock, cause, point) on the phase line ("took `mutex` while holding a leaf lock", must be 0), the first
/// 8 logged, and waits for `mutex` 10 s at most (then goes on without it, as with a map lock, free7). The
/// hang report prints each thread's held leaf locks. LeafMap: buffer_map_mutex (t_free_leaf, free7).
enum LeafLock : std::uint8_t {
    LeafMap, LeafViews, LeafRecycle, LeafHudDepth, LeafLocations, LeafStencilOwners, LeafKnownMeta, LeafOrderBook,
    LeafRegistryShard, LeafRegistryChanges, LeafSuperseded, LeafLongSets, LeafLocks
};
inline constexpr std::array<const char*, LeafLocks> kLeafNames{
    "buffer_map_mutex", "views_mutex", "recycle_mutex", "hud_depth_mutex", "locations_mutex", "stencil_owners_mutex",
    "known_meta_mutex", "order_book shard", "registry shard", "registry changes_mutex", "superseded_mutex",
    "long_sets_mutex"};
inline thread_local std::uint32_t t_leaf_mask = 0;
inline thread_local std::array<std::uint8_t, LeafLocks> t_leaf_depth{};
inline void LeafPublish() {
    if (WhereSlot* w = WhereMine()) w->leaves.store(t_leaf_mask, std::memory_order_relaxed);
}
/// Marks a leaf lock held for a scope (declared right after the lock); Leave/Enter around an early unlock.
class LeafHold {
public:
    explicit LeafHold(LeafLock lock) : l{lock} {
        if (WhereOn()) Enter();
    }
    // Enter: marks it held (again); Leave: not held (an early unlock, or a lock not taken).
    ~LeafHold() {
        if (in) Leave();
    }
    void Enter() {
        if (in || !WhereOn()) return;
        in = true;
        if (t_leaf_depth[l]++ == 0) t_leaf_mask |= 1u << l, LeafPublish();
    }
    void Leave() {
        if (!in) return;
        in = false;
        if (--t_leaf_depth[l] == 0) t_leaf_mask &= ~(1u << l), LeafPublish();
    }
    LeafHold(const LeafHold&) = delete;
    LeafHold& operator=(const LeafHold&) = delete;

private:
    LeafLock l;
    bool in = false;
};
/// [lock][cause][point or bit, low 6 bits]: takes of `mutex` by a free draw holding the lock (must be 0).
inline std::array<std::array<std::array<std::atomic<std::uint32_t>, 64>, 4>, LeafLocks> g_leaf_takes{};
inline std::atomic<std::uint64_t> g_leaf_takes_all{0};
inline void NoteLeafTake(std::uint32_t mask, std::uint32_t cause, std::uint32_t at) {
    g_leaf_takes_all.fetch_add(1, std::memory_order_relaxed);
    std::string held;
    for (std::uint32_t l = 0; l < LeafLocks; ++l) {
        if ((mask >> l & 1) == 0) continue;
        g_leaf_takes[l][cause & 3][at & 63].fetch_add(1, std::memory_order_relaxed);
        held += held.empty() ? "" : ", ";
        held += kLeafNames[l];
    }
    static std::atomic<std::uint32_t> logged{0};
    if (logged.fetch_add(1, std::memory_order_relaxed) >= 8) return;
    std::fprintf(stderr,
                 "[FEAT-SGT-079 free26] a draw without `mutex` went to take it holding a leaf lock (%s) at cause %u "
                 "point %u (0 mark or take point, 1 hard ordered bit, 2 site; must be 0)\n",
                 held.c_str(), cause & 3, at & 0xff);
    std::fflush(stderr);
}
/// One thread's counts. Each is written by its own thread only (a plain add); the report reads
/// them and keeps the last values it saw, so nothing is ever reset.
struct alignas(64) Slot {
    std::atomic<std::uint8_t> kind{KindOther};
    std::atomic<std::uint8_t> owner{0xff}; ///< recorders: the DrawPipe owner (0 first, 1 second)
    std::atomic<std::uint64_t> handle{0}; ///< for the report's CPU-time read (0: none)
    std::array<std::atomic<std::uint64_t>, Buckets> t{};
    /// Lock waits and holds by site; [1] in a job, [0] outside one.
    std::array<std::array<std::atomic<std::uint64_t>, Sites>, 2> wait{}, hold{};
    std::array<std::atomic<std::uint64_t>, Kinds> waited_behind{}; ///< lock waits by the holder's kind
    std::array<std::atomic<std::uint64_t>, Phases> phase{};
    std::atomic<std::uint64_t> stop_in_hold{0}; ///< StopWait while holding `mutex` (also in hold)
    std::atomic<std::uint64_t> stop_in_job{0};  ///< StopWait in a job (also in InJob)
    std::atomic<std::uint64_t> yield_in_job{0}; ///< Yield in a job (also in InJob)
    std::atomic<std::uint64_t> holds{0}, waits{0}, jobs{0}, clock_reads{0}, shared_ops{0};
    std::atomic<std::uint64_t> runs{0}; ///< recorders: runs ended (leave or end items, the turn handed over)
    /// The sequencer: time in ReplayMerged waiting for a list or a mark of an owner (in busy).
    std::atomic<std::uint64_t> seq_follow{0};
    /// Stage lookups (see Lookup): counts, and the ticks and number of the sampled ones.
    std::array<std::atomic<std::uint64_t>, Lookups> look{};
    std::array<std::atomic<std::uint64_t>, Lookups> look_ticks{}, look_sampled{};
    OrderedCounts ord{}; ///< FEAT-SGT-079 (ordered1)
};

/// Threads with no slot (game threads changing mappings, the rest): shared totals by kind.
struct alignas(64) Shared {
    std::array<std::atomic<std::uint64_t>, Kinds> wait{}, hold{}, holds{};
    std::array<std::array<std::atomic<std::uint64_t>, Kinds>, Kinds> waited_behind{}; ///< [waiter][holder]
};

struct alignas(64) Overlap {
    std::atomic<std::uint32_t> count{0};
    std::atomic<std::uint64_t> since{0};
    std::atomic<std::uint64_t> total{0};
};

inline constexpr std::size_t kSlots = 16;
inline std::array<Slot, kSlots> g_slots{};
/// FEAT-SGT-079 (views2): jobs ended by slot, [0] with no command recorded into the recorder's own
/// ring, [1] with one (a recorder whose [1] stays 0 has no emit watch: its rings' counts are void).
inline std::array<std::array<std::atomic<std::uint64_t>, 2>, kSlots> g_job_emit{};
inline std::atomic<std::uint32_t> g_slot_count{0};
inline std::atomic<std::uint64_t> g_slots_refused{0};
inline Shared g_shared{};
inline Overlap g_jobs{};    ///< recorders in a job: time with 2 or more
inline Overlap g_waiting{}; ///< threads waiting for `mutex`: time with 1 or more (then one holds it)
inline std::atomic<std::uint8_t> g_holder_kind{Kinds};
/// FEAT-SGT-079 (free20): for the hang report (written only while it is on): the sequencer's command being
/// run (its exec function), and the list it replays (owner, first and last job; 0 outside a list). Its own line.
struct alignas(64) SeqNow {
    std::atomic<const void*> exec{nullptr};
    std::atomic<std::uint64_t> owner{0}, first{0}, last{0};
};
inline SeqNow g_seq_now;
#ifdef _WIN32
extern "C" char __ImageBase; ///< the module's base (the linker's), to print it module-relative
#endif
inline std::atomic<std::uint64_t> g_frames{0};
/// Set by the renderer: a handle for the calling thread the report can read CPU time with.
inline std::atomic<std::uint64_t (*)()> g_thread_handle{nullptr};
/// FEAT-SGT-079 (free41, SHADGT_RECORDER_B_LOCKTIME=1 only): the game-command (GC) thread's time, written by
/// that thread alone (relaxed stores), read by the 10 s report: its own line. Ticks are Ticks(). The waits:
/// [GcGame] for the game's submits (the loop's top), [GcDrain] for the recorders to run dry (SyncRecorder:
/// waits, flips, faults), [GcFlip] for a flip's VO label, [GcPush + owner] for space in an owner's queue
/// (Push). `making`: inside RecordDraw (a draw or dispatch job made and dealt; its push wait taken out).
/// `starved[owner][k]`: a job pushed while that owner's recorder waited for work: the time since the GC
/// thread's previous push to that owner, split by what filled it (k: decoding and making other jobs, a queue
/// full, a drain, a flip, the game).
enum GcWait : std::uint8_t { GcGame, GcDrain, GcFlip, GcPush, GcWaits = GcPush + 4 };
inline constexpr std::uint32_t kGcOwners = 4; ///< owners the queues are counted for (today 2)
struct alignas(64) GcTime {
    std::array<std::atomic<std::uint64_t>, GcWaits> wait{};
    std::atomic<std::uint64_t> making{0}, makes{0}, jobs{0}, handle{0};
    std::atomic<std::uint64_t> selecting{0}, selects{0}; ///< free42: of making, the pipeline selections ahead
    /// free42: the game's threads in the GNM driver's WaitGpuIdle (the next submit after a SubmitDone that found
    /// the recorders not done: held until the GpuIdle job, behind the whole frame, has run). Written under the
    /// driver's submit lock.
    std::atomic<std::uint64_t> game_blocked{0}, game_blocks{0}, game_idle_calls{0};
    std::array<std::array<std::atomic<std::uint64_t>, 5>, kGcOwners> starved{};
    std::array<std::atomic<std::uint64_t>, kGcOwners> starved_jobs{};
    std::array<std::atomic<std::uint64_t>, kGcOwners> starved_other{}; ///< jobs pushed to other owners in those gaps
    /// free44 (SHADGT_GC_SELECT_MEMO=1): selections whose key was the memo's (hits) and those that went
    /// through the map (misses).
    std::atomic<std::uint64_t> memo_hits{0}, memo_misses{0};
};
inline GcTime g_gc{};
inline thread_local bool t_gc_thread = false; ///< set by the GC thread on itself (timed only)
inline void GcAdd(std::atomic<std::uint64_t>& c, std::uint64_t v) { // single writer: no locked add
    c.store(c.load(std::memory_order_relaxed) + v, std::memory_order_relaxed);
}
/// FEAT-SGT-079 (free56, SHADGT_RECORDER_B_LOCKTIME=1 only): where the GC thread's pipeline selection goes. Written by
/// the GC thread alone (GcAdd), inside a selection only (t_sel_timing, set by the selection on the GC thread: the
/// recorders run the same functions untimed). Parts nest: the report prints each part's own time (its children taken
/// out) and what no part holds. Ticks are Ticks().
enum SelPart : std::uint32_t {
    SelDraw,        ///< a draw's whole selection (SelectPipelineAhead past its filter)
    SelDispatch,    ///< a dispatch's whole selection (SelectComputePipelineAhead)
    SelLockWait,    ///< taking the lookup lock (exclusive) at a selection's start
    SelLookup,      ///< GetGraphicsPipelineUnlocked / GetComputePipeline (inside the lock)
    SelKey,         ///< RefreshGraphicsKey / RefreshComputeKey
    SelProgram,     ///< GetProgram (a stage's translation search)
    SelWalk,        ///< RefreshFlatBuf (the walker's reads of game memory)
    SelCompare,     ///< the specialization compare (packed or full) and TryMatchingSpecialization
    SelVertexFmt,   ///< the vertex formats from the fetch shader's V#s (key)
    SelMap,         ///< PipelineForCurrentKey (memo, map, install)
    SelKeepAlive,   ///< KeepAlive
    SelStageCopy,   ///< CopySelectedStages / CopyComputeStage
    SelRuntime,     ///< FEAT-SGT-079 (free57): BuildRuntimeInfo inside GetProgram
    SelParts
};
/// FEAT-SGT-079 (free57): the same-search skip and the occlusion entries, counted by outcome with
/// SHADGT_RECORDER_B_LOCKTIME=1 only (SkipCount). Relaxed adds: the search runs on the GC thread and on the threads that
/// look pipelines up under the exclusive lock; the occlusion entries on the sequencer.
enum SkipKind : std::uint32_t {
    // free57 SHADGT_GC_SAME_SKIP=1: the stage's search was the same as its last (program, runtime info, program
    // table, permutations): straight to the last match's check, the search's own setup skipped.
    SameHit, SameNoRecord, SameIneligible, SameHash, SameRuntime, SameTable, SameModules, SameJobs, SameLastFailed,
    SameChecked, SameDisagree,
    // FEAT-SGT-079 (free58) SHADGT_OCCLUSION_SEQ=1: the occlusion flushes the sequencer ran, the queries it copied
    // (ended by the flush's own use, in a list spliced before), the ones it filled visible instead, the begins it
    // left out (the slot not reset yet) and the resets of a slot ended by another use than the flush's.
    OccFlushes, OccCopied, OccVisible, OccBeginSkipped, OccOtherUseReset,
    // free59 SHADGT_OCCLUSION_SEQ=2: ZPASS events the replay side ran, ZPASS predications it set, found no slot for,
    // could not flush (drawn as before), predications recorded while a HUD list was current, draws it predicated.
    OccEvents, OccPredSet, OccPredNoSlot, OccPredNotFlushed, OccPredHud, OccDrawsPredicated,
    SkipKinds
};
inline std::array<std::atomic<std::uint64_t>, SkipKinds> g_skip{};
inline void SkipCount(SkipKind k) {
    if (Timed()) g_skip[k].fetch_add(1, std::memory_order_relaxed);
}
struct alignas(64) SelTime {
    std::array<std::atomic<std::uint64_t>, SelParts> ticks{}, n{};
    std::atomic<std::uint64_t> draws{0}, indirect{0}, quads{0}, dispatches{0};
};
inline SelTime g_sel{};
inline thread_local bool t_sel_timing = false;
/// Times one part of a GC-thread selection (nothing outside one).
class SelScope {
public:
    explicit SelScope(SelPart which) {
        if (!t_sel_timing) return;
        at = which;
        from = Ticks();
    }
    ~SelScope() {
        if (!from) return;
        GcAdd(g_sel.ticks[at], Ticks() - from);
        GcAdd(g_sel.n[at], 1);
    }
    SelScope(const SelScope&) = delete;
    SelScope& operator=(const SelScope&) = delete;

private:
    std::uint64_t from = 0;
    SelPart at = SelDraw;
};
/// Turns the part timers on for a GC-thread selection (the GC thread with LOCKTIME only).
struct SelTiming {
    const bool before = t_sel_timing;
    SelTiming() {
        t_sel_timing = t_gc_thread && Timed();
    }
    ~SelTiming() {
        t_sel_timing = before;
    }
    SelTiming(const SelTiming&) = delete;
    SelTiming& operator=(const SelTiming&) = delete;
};
/// FEAT-SGT-079 (free44, timed only): a recorder's turn waits by the kind of the job it waited for (the
/// command thread's job books: 0 unknown, 1 and 2 draws, 3 a dispatch, 4 a label write, 5 a copy, 6 another
/// record, 7 a safe record, 8 a command from another thread), per recorder slot (0 the first owner).
inline constexpr std::uint32_t kTurnKinds = 9;
struct alignas(64) TurnByKind {
    std::array<std::atomic<std::uint64_t>, kTurnKinds> ticks{}, waits{};
};
inline constexpr std::uint32_t kTurnRecorders = 8; ///< free50: as kFreeRecorders (declared below)
inline std::array<TurnByKind, kTurnRecorders> g_turn_kind{}; ///< free45: a recorder's own lines; free50: by slot (N)
/// Times a GC-thread wait (nothing when not timed or not the GC thread).
class GcWaitScope {
public:
    explicit GcWaitScope(std::uint32_t which) {
        if (!t_gc_thread) return;
        at = which;
        from = Ticks();
    }
    ~GcWaitScope() {
        if (from) GcAdd(g_gc.wait[at], Ticks() - from);
    }
    GcWaitScope(const GcWaitScope&) = delete;
    GcWaitScope& operator=(const GcWaitScope&) = delete;

private:
    std::uint64_t from = 0;
    std::uint32_t at = 0;
};
inline std::uint64_t GcWaitSum() {
    std::uint64_t sum = 0;
    for (const auto& c : g_gc.wait) sum += c.load(std::memory_order_relaxed);
    return sum;
}
/// A job pushed to `owner`'s queue (GC thread, timed only; called before any wait for space): counted, and
/// when that owner's recorder was looking for work (its spin or sleep), the time since the GC thread's previous
/// push to THAT owner is split into starved (and the jobs pushed to other owners meanwhile are counted).
inline void GcNotePush(std::uint32_t owner, bool recorder_idle) {
    if (owner >= kGcOwners) return;
    static thread_local std::array<std::uint64_t, kGcOwners> last{};
    static thread_local std::array<std::uint64_t, kGcOwners> pushes_seen{};
    static thread_local std::array<std::array<std::uint64_t, GcWaits>, kGcOwners> seen{};
    static thread_local std::uint64_t pushes = 0;
    const std::uint64_t now = Ticks();
    std::array<std::uint64_t, GcWaits> cur{};
    for (std::uint32_t k = 0; k < GcWaits; ++k) cur[k] = g_gc.wait[k].load(std::memory_order_relaxed);
    GcAdd(g_gc.jobs, 1);
    ++pushes;
    if (recorder_idle && last[owner] != 0) {
        const auto& was = seen[owner];
        std::array<std::uint64_t, 5> part{};
        for (std::uint32_t q = 0; q < 4; ++q) part[1] += cur[GcPush + q] - was[GcPush + q];
        part[2] = cur[GcDrain] - was[GcDrain];
        part[3] = cur[GcFlip] - was[GcFlip];
        part[4] = cur[GcGame] - was[GcGame];
        const std::uint64_t gap = now - last[owner];
        const std::uint64_t waited = part[1] + part[2] + part[3] + part[4];
        part[0] = gap > waited ? gap - waited : 0;
        for (std::uint32_t k = 0; k < 5; ++k) GcAdd(g_gc.starved[owner][k], part[k]);
        GcAdd(g_gc.starved_jobs[owner], 1);
        GcAdd(g_gc.starved_other[owner], pushes - 1 - pushes_seen[owner]);
    }
    seen[owner] = cur;
    last[owner] = now;
    pushes_seen[owner] = pushes;
}

struct ThreadState {
    Slot* slot = nullptr;
    bool refused = false;
    std::uint8_t kind = KindOther;
    std::uint8_t hold_kind = KindOther; ///< the kind of this thread's outermost hold
    bool in_job = false;
    std::uint64_t job_start = 0;
    std::uint32_t depth = 0; ///< `mutex` holds (recursive)
    std::uint64_t hold_start = 0;
    std::uint8_t hold_site = 0;
    std::uint64_t phase_last = 0;
    std::array<std::uint8_t, 32> phase_stack{};
    std::uint32_t phase_depth = 0;
    std::array<std::uint32_t, 32> look_seq{}; ///< one lookup in 16 is timed, by its first kind
    /// ordered1: this job's bits, the bits since the innermost lookup began, the job kinds, the
    /// sites entered, the bits set in the emit and pipeline phases, the job's lock and stop waits,
    /// the slot's phase totals at the job's start, ordered notes made.
    std::uint32_t job_bits = 0;
    std::uint32_t scope_bits = 0;
    std::uint8_t job_kinds = 0;
    std::uint64_t job_sites = 0;
    std::uint32_t emit_bits = 0, pipe_bits = 0;
    std::uint64_t job_wait = 0;
    std::array<std::uint64_t, Phases> job_phase{};
    std::uint64_t events = 0;
    std::uint32_t look_depth = 0;
    std::uint32_t repeat_seq = 0;
    /// FEAT-SGT-079 (views2): this job's first hard bit and first book bit were seen; a command
    /// was recorded into the recorder's own ring in this job (its emit watch).
    bool hard_seen = false, book_seen = false, emitted = false;
    /// FEAT-SGT-079 (free1, SHADGT_RECORDER_B_FREE=1): the job is a free candidate (a draw);
    /// the mutex-only reads it made (FreeRead bits); its first hard bit and that bit's phase.
    bool free_cand = false;
    std::uint64_t free_reads = 0;
    std::uint8_t first_bit = 0xff, first_phase = 0;
};
inline thread_local ThreadState t_state;

inline void Add(std::atomic<std::uint64_t>& c, std::uint64_t v) {
    c.store(c.load(std::memory_order_relaxed) + v, std::memory_order_relaxed);
}

/// Gives the calling thread a slot (recorders, the sequencer); then only fills in a missing handle.
inline Slot* Register(Kind kind, std::uint8_t owner = 0xff) {
    ThreadState& s = t_state;
    if (s.slot) {
        if (s.slot->handle.load(std::memory_order_relaxed) == 0) {
            if (auto* get = g_thread_handle.load(std::memory_order_relaxed)) {
                s.slot->handle.store(get(), std::memory_order_relaxed);
            }
        }
        return s.slot;
    }
    if (s.refused) return nullptr;
    s.kind = kind;
    const std::uint32_t at = g_slot_count.fetch_add(1, std::memory_order_relaxed);
    if (at >= kSlots) {
        s.refused = true;
        g_slots_refused.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    s.slot = &g_slots[at];
    s.slot->kind.store(kind, std::memory_order_relaxed);
    s.slot->owner.store(owner, std::memory_order_relaxed);
    if (auto* get = g_thread_handle.load(std::memory_order_relaxed)) {
        s.slot->handle.store(get(), std::memory_order_relaxed);
    }
    return s.slot;
}

inline void Enter(Overlap& o, std::uint32_t at, std::uint64_t now) {
    if (o.count.fetch_add(1, std::memory_order_acq_rel) + 1 == at) o.since.store(now, std::memory_order_relaxed);
}
inline void Leave(Overlap& o, std::uint32_t at, std::uint64_t now, std::uint64_t own_start) {
    if (o.count.fetch_sub(1, std::memory_order_acq_rel) == at) {
        // Not before this thread's own start: another may not have stored its `since` yet.
        std::uint64_t from = o.since.load(std::memory_order_relaxed);
        if (from < own_start) from = own_start;
        if (now > from) o.total.fetch_add(now - from, std::memory_order_relaxed);
    }
}

/// A wait of a thread with a slot, timed into a bucket.
class WaitScope {
public:
    explicit WaitScope(Bucket bucket) {
        // FEAT-SGT-079 (free19): the hang report's word for the wait (turn, stop, yield, queue).
        if (WhereOn() && (bucket == Turn || bucket == StopWait || bucket == Yield || bucket == QueueWait)) {
            where_on = true;
            where_before = SetWhere(bucket == Turn ? AtTurn : bucket == StopWait ? AtStopWait : bucket == Yield ? AtYield : AtQueueWait);
        }
        if (!Timed() || !t_state.slot) return; // free30
        which = bucket;
        start = Ticks();
    }
    ~WaitScope() {
        if (where_on) RestoreWhere(where_before); // FEAT-SGT-079 (free19)
        if (start == 0) return;
        const std::uint64_t took = Ticks() - start;
        ThreadState& s = t_state;
        Slot* me = s.slot;
        Add(me->t[which], took);
        if (which == StopWait) {
            if (s.depth != 0) Add(me->stop_in_hold, took);
            if (s.in_job) Add(me->stop_in_job, took);
        } else if (which == Yield && s.in_job) {
            Add(me->yield_in_job, took);
        }
        if (s.in_job && which != Turn) s.job_wait += took; // ordered1: net of stop and yield waits
        Add(me->clock_reads, 2);
    }
    WaitScope(const WaitScope&) = delete;
    WaitScope& operator=(const WaitScope&) = delete;

private:
    Bucket which = Turn;
    std::uint64_t start = 0;
    std::uint32_t where_before = 0; ///< FEAT-SGT-079 (free19)
    bool where_on = false;
};

/// FEAT-SGT-079 (free1, SHADGT_RECORDER_B_FREE=1 with the switch above; stage 1, counting only:
/// nothing changes what a job does). Draws are the free candidates; at the job's end each is
/// classed by what it did (ordered1) and by the state only `mutex` protects that it touched: the
/// DIAG-SGT-023 sites g_free_site_mask names (entered at all), and the marks NoteFreeRead sets
/// where a site passes its per-job early tests. free4: values 2 (draws skip the turn) and 3 (draws
/// also run without `mutex` until a mark needs it) change behaviour; see FreeLevelOf.
inline char FreeAsked() {
    static const char value = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_FREE");
        return env && env[0] >= '1' && env[0] <= '9' ? env[0] : '\0';
    }();
    return value;
}
/// FEAT-SGT-079 (free30): a phase-line count, kept only when timed (a shared atomic per draw otherwise).
inline void Count(std::atomic<std::uint64_t>& c, std::uint64_t n = 1) {
    if (Timed()) c.fetch_add(n, std::memory_order_relaxed);
}
inline bool FreeOn() {
    return FreeAsked() != '\0' && On();
}
/// FEAT-SGT-079 (free2, SHADGT_RECORDER_B_CONVERT=1, test; off by default): the conversions that
/// change a path rather than a type: shared counters and flags a draw moves take an atomic
/// read-modify-write (the write clock, the arena counters, the per-frame drop flag), so two
/// recorders with no lock would not lose or repeat one. The turn and `mutex` stay on. Off: today's
/// load-then-store, counted by the free1 line where it is shared.
inline bool FreeConvert() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_CONVERT");
        return env && env[0] == '1';
    }();
    return on;
}
/// State only `mutex` protects, met past a site's own early tests (or no site of its own).
enum FreeRead : std::uint8_t {
    // one plain value each: made per-thread or atomic, they would stop counting
    FreeTexClamp,      ///< VideoCore::g_texture_extent_clamp, a global set per draw (draw.cpp)
    FreeBindHash,      ///< g_bind_hash, a global set per stage bind (DIAG-SGT-003)
    FreeHudFlag,       ///< Begin: temporal.hud_batch_open
    FreeDropFlag,      ///< DropDuePerFrameRegions: per_frame_drop_due
    FreeAheadCounters, ///< AheadCommit: arena.stale / arena.bound
    FreeEasyEnd,
    // shared books and picture state
    FreeTextureFlags = FreeEasyEnd, ///< a texture memo hit's quiet test: plain rewrite / stencil / rewrite_seen
    FreeMirrorStamp,   ///< a buffer memo hit stamped in place (no hit run open)
    FreeRewriteFlags,  ///< ApplyRewrite: plain rewrite / stencil_clear_pending
    FreeRewriteWork,   ///< ApplyRewrite past them
    FreeNewList,       ///< Begin past its open-list test
    FreeTargetsOffMemo,///< ResolveTargets with no memo answer
    FreeWritebacksWork,///< WritebacksBefore with GPU writes
    FreePrepareWork,   ///< PrepareImages past its no-work test
    FreeLongSetsWork,  ///< LongSetsUpkeep past its empty test
    FreeDropDue,       ///< DropDuePerFrameRegions with a drop due
    FreeMirrorDirty,   ///< RefreshMirror with dirty pages
    FreeHudClose,      ///< Begin closing the HUD batch
    FreePictureWritten,///< free2: the write clock's load-then-store (NextWriteVersion) without CONVERT
    FreeFillHistory,   ///< NoteWrites: the registry's fill history forgotten (not read past)
    FreeCpuWriteback,  ///< NoteWrites: a colour target's CPU write-back test (not read past)
    FreeWritebackQueued, ///< QueueWriteback: the shared write-back list
    FreePipelineFull,  ///< the pipeline lookup past its shared try (LookupMutex; install not read)
    FreeLongSetsUnlocked, ///< a long set found or stored with long_sets_mutex not held
    FreeDownstreamHooks,  ///< free2: S8's way back applied at a use (S8Restale; not read past)
    FreeLayerCheck,    ///< free3: LayersRewritten applied a change (MarkStale); the no-change call is unmarked
    FreeMirrorLive,    ///< free2: MirrorHolding answered from the live mirror index (no view answer)
    FreeMirrorCandidate, ///< free2 (unused since free3): the not-mirrored path is own locks and commuting
    FreeViewCheck,     ///< free2: a view's check against the live index (S10, S11, S13, S16; rebuild or sample); check-only
    FreeRegionWork,    ///< free2: RefreshRegion with dirty pages or held marks
    FreeMirrorIntents, ///< free2: V1Emit with mirror intents to hand on (MapEmit not read)
    FreeSnapshotUnread,///< free2: SnapshotRange's protection slow path or sparse copy (not read)
    FreeImportWork,    ///< free2: Import past its own memo (a new span view or a coverage miss)
    FreeHudOpen,       ///< free2: a HUD draw opens or extends the batch (other recorders branch on it)
    FreeRegionLive,    ///< free3: a region lookup or walk answered from the live index (no view answer)
    FreeWritebackRead, ///< free3: QueueWriteback of a picture already queued (the shared list read only)
    // free6: points where a draw without `mutex` takes it (FreeTake); not marks: free1 never counts them
    FreeOneOff,        ///< a draw with no pipeline (one-off books, skipped-draw work) or OneOffDiagAll
    FreeDrawTail,      ///< the draw past its pipeline's install (targets, bindings, pass, emit: not free yet)
    // free7: take points (FreeTake), as free6's
    FreeIndirect,      ///< an indirect draw's arguments (ResolveIndirect: not audited free)
    FreeDisplayTail,   ///< a draw into a display buffer or a HUD map, with DLSS asked, a low-resolution composition or a frame dump on
    FreeMapWrite,      ///< buffer_map_mutex taken exclusively (a region or mirror index change: work)
    FreeRareWork,      ///< rare work not audited free: DepthStandIn's picture, a depth twin's sync, a hi-res UI display
    FreeBindTail,      ///< the draw past its bindings (vertices, HUD batch, prepare, pass, emit: not free yet)
    // free50: take point (FreeTake), as free6's
    FreePreamble,      ///< OPEN_EARLY: a preamble step that needs `mutex` (shared deal, filters, prepared draw...)
    FreeReads
};
static_assert(FreeReads <= 64);
/// free2: the batch that converts each mark (0: work found, which makes the job not free and stays).
inline constexpr std::array<std::uint8_t, FreeReads> kFreeBatch{
    1, 1, 1, 1, 1,                         // clamp, bind hash, HUD flag, drop flag, arena counters
    2, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0,    // texture flags .. HUD close
    2, 0, 0, 0, 0, 0, 0,                   // picture written .. S8 way back (batch 3's are work now)
    0, 4, 4, 4, 0, 0, 4, 0, 0, 4, 0,       // layer check .. write-back read
    0, 0,                                  // free6: one-off, draw tail (take points)
    0, 0, 0, 0, 0,                         // free7: indirect .. bind tail (take points)
    0};                                    // free50: preamble (take point)
/// The marks of batches 1 to k ([k]). The sites left in kMutexOnlySites are all work: never left out.
inline constexpr std::array<std::uint64_t, 5> kFreeBatchMask = [] {
    std::array<std::uint64_t, 5> m{};
    for (std::uint32_t k = 1; k < 5; ++k)
        for (std::uint32_t i = 0; i < FreeReads; ++i)
            if (kFreeBatch[i] != 0 && kFreeBatch[i] <= k) m[k] |= std::uint64_t{1} << i;
    return m;
}();
inline constexpr std::uint64_t kFreeEasy = kFreeBatchMask[1];
/// free3: our own checks against the live index: still run and counted by mark, but a job they
/// touch is not counted as touched for them (B's sequencer-side answer check is their successor).
inline constexpr std::uint64_t kFreeCheckOnly = std::uint64_t{1} << FreeViewCheck;
/// free7: live index reads that need no `mutex` while the map lock is held (NoteFreeRead).
inline constexpr std::uint64_t kFreeUnderMap = std::uint64_t{1} << FreeRegionLive | std::uint64_t{1} << FreeMirrorLive;
struct FreeCounts {
    using C = std::atomic<std::uint64_t>;
    /// net ticks: ordered1's net (the job's time less its stop, yield and lock waits)
    C cand_jobs{}, cand_net{}, clean_jobs{}, clean_net{}, easy_jobs{}, easy_net{}, all_jobs{}, all_net{};
    C cand_draw_only{}, draw_only_not_cand{}; ///< cross-check with ordered1's draw row
    std::array<C, 3> cls_jobs{}, cls_net{};               ///< candidates by ordered1 class
    std::array<C, OrdBits> hard_bit{};                    ///< hard candidates by their first hard bit
    std::array<C, Phases + 1> hard_phase{};               ///< ... by its phase (Phases: none)
    std::array<C, 64> site_jobs{};                        ///< freed-class candidates by site entered
    std::array<C, FreeReads> read_jobs{};                 ///< ... by mark
    C touched_jobs{}, touched_net{};                      ///< ... that touched any mutex-only state
    /// ... whose only touch but the one-value marks is this site / this mark (what its fix frees)
    std::array<C, 64> sole_site{}, sole_site_net{};
    std::array<C, FreeReads> sole_read{}, sole_read_net{};
    /// by recorder slot: all jobs, freed-class clean, clean but for the one-value marks (net ticks)
    std::array<C, 16> slot_all{}, slot_clean{}, slot_easy{};
    /// all jobs: copies/barriers only (ordered1's recorded_only), and of them with a global barrier
    /// (GlobalBarrierWith runs FlushWritebacks: passes.cpp), jobs and net ticks.
    C ro_jobs{}, ro_net{}, ro_gb_jobs{}, ro_gb_net{};
    /// free2: freed-class jobs clean once batches 1 to k ([k]) are converted, jobs and net ticks
    std::array<C, 5> excl_jobs{}, excl_net{};
};
inline FreeCounts g_free{};
/// The DIAG-SGT-023 sites that read or write state only `mutex` protects, counted when entered
/// (set by the report from ordered_timing.h's inventory).
inline std::atomic<std::uint64_t> g_free_site_mask{0};

/// FEAT-SGT-079 (free4, SHADGT_RECORDER_B_FREE=2 or 3 with LOCKTIME=1; test, off by default). The
/// configured level: 0 off, 1 count only, 2 draws skip the turn (and the first owner's leave item
/// does), 3 draws also run without `mutex` from the end of RecordDraw's preamble until a point
/// that needs it (a free mark, a hard ordered bit, a mutex-only site, a main-ring command), where
/// the draw takes `mutex` and keeps it to its end. Non-draw jobs keep the turn and their own
/// whole-job lock. The renderer allows 2 and 3 only with its prerequisites (g_free_allowed).
inline std::uint32_t FreeConfigured() {
    static const std::uint32_t level = [] {
        if (!FreeOn()) return 0u;
        const char c = FreeAsked();
        return c == '2' ? 2u : c == '3' ? 3u : 1u;
    }();
    return level;
}
/// FEAT-SGT-079 (free50, SHADGT_RECORDER_B_DUE_OPS=1; off by default): at level 3 configured, a recorder's draw
/// or dispatch in a job no longer runs the scheduler's due operations (PopPendingOperations: frees and other
/// callbacks whose GPU tick is done) in its preamble; every submit still runs them, after its sessions.
inline bool DueOpsAtSubmitOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_DUE_OPS");
        return env && env[0] == '1';
    }();
    return on;
}
/// FEAT-SGT-079 (free50, SHADGT_RECORDER_B_OPEN_EARLY=1; off by default): a level-3 draw in a recorder's job
/// does not take `mutex` for its preamble: it is opened from its start (FreeLock's early form), and each
/// preamble step that needs `mutex` takes it there (FreeTake(FreePreamble)) and keeps it, as any take point.
/// A draw that then turns out not to open (prepared, UI class, given-back draws pending) takes it at that test.
inline bool OpenEarlyOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_OPEN_EARLY");
        return env && env[0] == '1';
    }();
    return on;
}
/// free4: set by the renderer once its prerequisites hold (logged there); until then 2 and 3 act as 1.
inline std::atomic<bool> g_free_allowed{false};
/// free4 (SHADGT_RECORDER_B_FREE_ALT): 0 = the configured level for every job; otherwise
/// boundary << 8 | level before << 4 | level from the boundary on (jobs numbered from it).
inline std::atomic<std::uint64_t> g_free_switch{0};
/// free4: why the level fell back to 1 for good (0: it did not): 1 a mark waited 1 s for `mutex`,
/// 3 a recorder waited 100 ms for ring space with no run open (2, a turn's 2 s, is counted only).
inline std::atomic<std::uint32_t> g_free_fallback{0};
inline void FreeFallback(std::uint32_t why) {
    std::uint32_t none = 0;
    g_free_fallback.compare_exchange_strong(none, why, std::memory_order_relaxed);
}
/// free4: the level job `job` runs at (read once per job, by its recorder).
inline std::uint32_t FreeLevelOf(std::uint64_t job) {
    const std::uint32_t c = FreeConfigured();
    if (c < 2) return c;
    if (!g_free_allowed.load(std::memory_order_relaxed) || g_free_fallback.load(std::memory_order_relaxed) != 0) {
        return 1;
    }
    const std::uint64_t v = g_free_switch.load(std::memory_order_acquire);
    std::uint32_t level = v == 0 ? c : std::uint32_t(job >= (v >> 8) ? (v & 15) : ((v >> 4) & 15));
    // The mutex-only sites are set at the first report: until then a draw would not stop at them.
    if (level == 3 && g_free_site_mask.load(std::memory_order_relaxed) == 0) level = 2;
    return level;
}
/// free10 (SHADGT_RECORDER_B_FREE_TURN=1; test, off by default): draws at level 2 or 3 keep the
/// turn, as at level 1 (jobs recorded in job order); level 3 still runs them without `mutex`. A
/// bisect: what level 3 gets wrong with it off and right with it on is decided in arrival order.
inline bool FreeKeepsTurn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_FREE_TURN");
        return env && env[0] == '1';
    }();
    return on;
}
/// free10: whether job `job`'s draws skip the turn (level 2 or 3, FREE_TURN off).
inline bool FreeSkipsTurn(std::uint64_t job) {
    return FreeLevelOf(job) >= 2 && !FreeKeepsTurn();
}
/// free10 (SHADGT_RECORDER_B_FREE_UI=1; test, off by default): a draw into a display buffer, a
/// high-resolution UI proxy's address, or with DLSS asked keeps `mutex` from its start (not
/// opened). It keeps the lock, not the job order: FREE_TURN is the order's bisect.
inline bool FreeUiLocked() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_FREE_UI");
        return env && env[0] == '1';
    }();
    return on;
}
/// free4: a draw running without `mutex` on this thread (m set) and whether it took it since.
struct FreeHold {
    std::recursive_mutex* m = nullptr;
    bool held = false;
    std::uint32_t rec = 0;  ///< free6: the recorder slot (FreeLock::Open)
    std::uint64_t from = 0; ///< free6: when it let `mutex` go (ticks)
};
/// free6: the recorder slots the phase line counts by (slots past it count in the last).
inline constexpr std::uint32_t kFreeRecorders = 8;
static_assert(kTurnRecorders == kFreeRecorders); // FEAT-SGT-079 (free50)
/// free6: the phase line's counts, taken (exchanged) by FreeFrame at each phase's end. cls: took
/// `mutex` at a mark / hard ordered bit / mutex-only site / main-ring command; by_*: the mark or
/// take point, the first hard bit, the site; per recorder slot: draws opened, their ticks without
/// `mutex`, their ticks from opening to their end.
struct FreePhase {
    using C = std::atomic<std::uint64_t>;
    std::array<C, 4> cls{};
    std::array<C, FreeReads> by_read{};
    std::array<C, OrdBits> by_bit{};
    std::array<C, 64> by_site{};
    std::array<C, kFreeRecorders> opened{}, free_ticks{}, open_ticks{};
    std::array<C, kFreeRecorders> ended_free{}; ///< free7: draws that reached their end without `mutex`
    /// FEAT-SGT-079 (free21, FREE_DEPTH=2): the draws past their bindings, by recorder slot: those that went on
    /// without `mutex` (no reason to take it there), and the takes by reason (FreeTailReason); then where such a
    /// draw took it later in its tail at a point of its own (FreeTailPoint; the marks are counted by point too).
    std::array<C, kFreeRecorders> tail_clean{};
    std::array<C, 16> tail_reason{};
    std::array<C, 8> tail_point{};
    C fallbacks{}; ///< free7: fall-backs to level 1 (a take point waited 10 s)
    /// FEAT-SGT-079 (free23): the display family's takes (FreeDisplayTail) by what the draw is, the first that
    /// holds in kDisplayKindNames' order (they add up to the take's count).
    std::array<C, 8> display_kind{};
    /// FEAT-SGT-079 (free23): a binder job's placeholder reached on the sequencer after a later job's of the same
    /// binder (its commands already replayed there): skipped, not replayed again (must be 0).
    C binder_late{};
    /// FEAT-SGT-079 (free25): targets off the memo resolved by a free draw: found without `mutex`, and the takes
    /// there for a make (or a superseded picture) and for a new view; "HUD map" class draws gone on free.
    C targets_found{}, targets_make{}, targets_view{}, hud_map_free{};
    /// FEAT-SGT-079 (free26): multi-sample depth positions kept by job: writes, reads as of a job, reads below
    /// every point kept (must be 0; written_locations used), change points dropped past 64, and writes by a
    /// job below one that already read, changing what it got (late: must be 0; that reader drew with stale
    /// positions, nothing orders the two recorders' jobs here).
    C loc_writes{}, loc_reads{}, loc_misses{}, loc_drops{}, loc_late{};
    /// FEAT-SGT-079 (free27): new lists begun by a draw without `mutex`: without it, and taking it by
    /// reason; indirect draws that looked their arguments up without it.
    C region_free{}, region_due{}; ///< free28: region uses with no due pages in range done free; uses that found some
    C held_free{}, held_in_range{}; ///< free29: uses with held marks in the region, none in range (free); some in range
    /// free30: source refreshes as of the job; of them with copies (took `mutex`), with none (did not); a source
    /// written by a later job (the flag set again); a reader below the kept history (late); quiet binds refused
    /// because a later job took the flag; picks that differ from the live versions' (a source written by a later job
    /// counted as newer there, or held by a later job's copy there).
    C src_asof{}, src_asof_copies{}, src_asof_none{}, src_later{}, src_late{}, src_not_quiet{}, src_differs{};
    C begin_free{}, begin_lost{}, indirect_free{}, indirect_drawn_free{}, indirect_skipped_free{}, indirect_again{};
    std::array<C, 4> begin_take{}; ///< by FreeBeginReason (declared below; checked there)
};
/// FEAT-SGT-079 (free23): FreePhase::display_kind's names.
enum DisplayKind : std::uint32_t { KindDisplay, KindHudMap, KindTemporal, KindComposition, KindDumpOrExposure, DisplayKinds };
inline constexpr std::array<const char*, DisplayKinds> kDisplayKindNames{
    "display target", "HUD map (multisampled, with depth)", "DLSS asked (any draw)", "low-resolution composition",
    "frame dump or exposure log"};
inline FreePhase g_free_phase{};
inline thread_local FreeHold t_free{};
/// free4: this thread is inside an opened draw (counted in g_free_running), with mutex or not.
inline thread_local bool t_free_open = false;
/// free7: map locks (LeafSharedMutex: buffer_map_mutex, either mode) this thread holds. A take
/// point reached with one held is a lock-order fault (the holder of `mutex` may want the map lock):
/// counted with SHADGT_RECORDER_B_FREE_LEAF=1 (test, off by default), must be 0.
inline thread_local std::uint32_t t_free_leaf = 0;
/// free8: the stop rule's flag for this recorder (NativeRenderer::turn_free_waiting), set by its
/// work (TurnWork): 1 while a draw of it waits for `mutex` in FreeEscalate. Null: not a recorder.
inline thread_local std::atomic<std::uint32_t>* t_free_waiting = nullptr;
inline bool FreeLeafCheck() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_FREE_LEAF");
        return env && env[0] == '1';
    }();
    return on;
}
/// free7: [0] take points reached holding a map lock (FreeLeafCheck; must be 0), [1] of them that
/// waited 10 s and went on without `mutex` (counted always; must be 0).
inline std::array<std::atomic<std::uint64_t>, 2> g_free_leaf{};
/// free7 (SHADGT_RECORDER_B_FREE_DEPTH, with FREE=3; test): where a free draw takes `mutex` again
/// at the latest. 0: free6's point, right past its pipeline (FreeDrawTail); 1: past its
/// bindings (FreeBindTail), the stretch between taking it only where it touches
/// something `mutex` guards (the marks, hard ordered bits, mutex-only sites and the take points).
/// FEAT-SGT-079 (free21): 2 (the default at a configured FREE of 3; 1 elsewhere, and =1 restores free20): past
/// its bindings only for a reason (FreeTailReason); a draw with none goes on to its end without `mutex`, taking
/// it only where it touches something it guards. The write clock is then one atomic add (as CONVERT).
inline std::uint32_t FreeDepth() {
    static const std::uint32_t depth = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_FREE_DEPTH");
        if (env && env[0] >= '0' && env[0] <= '2') return std::uint32_t(env[0] - '0');
        return FreeConfigured() == 3 ? 2u : 1u;
    }();
    return depth;
}
/// FEAT-SGT-079 (free25, SHADGT_RECORDER_B_FREE25; on at a configured FREE of 3, =0 restores free24): a free
/// draw's targets off the memo found without `mutex` (only a make, a new view or a superseded picture takes
/// it), and a multisampled draw with depth (the "HUD map" class) no longer takes it at the display family's take.
inline bool Free25On() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_FREE25");
        return FreeConfigured() == 3 && !(env && env[0] == '0');
    }();
    return on;
}
/// FEAT-SGT-079 (free26, SHADGT_RECORDER_B_FREE26; on with free25, =0 restores free25): a multi-sample depth's
/// sample positions kept by job (written_locations as of the reader's job), so a multi-sample draw has no
/// "samples" reason to take `mutex` past its bindings.
inline bool Free26On() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_FREE26");
        return Free25On() && !(env && env[0] == '0');
    }();
    return on;
}
/// FEAT-SGT-079 (free27, SHADGT_RECORDER_B_FREE27; on with free26, =0 restores free26): a draw without
/// `mutex` begins a new list without it (its own ring's list, the opening full barrier as a command the
/// sequencer runs at the list's place) unless something there needs it (counted by reason), and looks its
/// indirect arguments up without it (GuestBuffer's own marks and bits as for every other buffer).
inline bool Free27On() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_FREE27");
        return Free26On() && !(env && env[0] == '0');
    }();
    return on;
}
/// FEAT-SGT-079 (free28, SHADGT_RECORDER_B_FREE28=0: as free27): a region use with no due pages in its own range
/// goes on without `mutex` (RefreshRegion).
inline bool Free28On() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_FREE28");
        return Free27On() && !(env && env[0] == '0');
    }();
    return on;
}
/// FEAT-SGT-079 (free29, SHADGT_RECORDER_B_FREE29=0: as free28): a region use with held flush marks in the region but
/// none in its own range goes on without `mutex` (RefreshRegion; the marks are PERF-GT7-262's).
inline bool Free29On() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_FREE29");
        return Free28On() && !(env && env[0] == '0');
    }();
    return on;
}
/// FEAT-SGT-079 (free30, SHADGT_RECORDER_B_FREE30=1; free32: off by default, it hung the GPU at true level 3): a
/// texture made of render targets is brought up to date as of the reading job (the sources' writes and the copies it
/// holds, by job), not as of arrival.
inline bool Free30On() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_FREE30");
        return Free29On() && env && env[0] == '1';
    }();
    return on;
}
/// FEAT-SGT-079 (free32, SHADGT_RECORDER_B_FREE32=0: as free31): with the turn skipped (a configured FREE of 2 or
/// 3), a fill of a render target's memory is recorded in the filling job's own list (its place in job order), not
/// left pending for whichever job touches the picture next in arrival order; an earlier job's fill that arrives
/// after a later job's write is recorded too (free8 left it out). =1: only the first half (free8's skip kept).
inline bool Free32On() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_FREE32");
        return FreeConfigured() >= 2 && !(env && env[0] == '0');
    }();
    return on;
}
/// FEAT-SGT-079 (free33, SHADGT_RECORDER_B_FREE33=0: as free32): with the turn skipped (a configured FREE of 2 or 3),
/// a texture made of render targets (NAT-104) is copied in by the job whose write it needs, not by the next reader
/// in arrival order: a source written by an earlier job after a later job's bind was recorded copies itself in at its
/// own job; a reader that copies a later job's write holds it only as of its own job (the flag stays for the later).
inline bool Free33On() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_FREE33");
        return FreeConfigured() >= 2 && !(env && env[0] == '0');
    }();
    return on;
}
/// FEAT-SGT-079 (free34, SHADGT_RECORDER_B_FREE34=0: as free33): with the turn skipped (a configured FREE of 2 or 3),
/// a buffer mirror whose last fill (its make, or a take of its dirty pages) was recorded by a later job than the
/// binding draw's is not bound by that draw: the fill replays after it. The draw reads guest memory in place instead.
inline bool Free34On() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_FREE34");
        return FreeConfigured() >= 2 && !(env && env[0] == '0');
    }();
    return on;
}
/// FEAT-SGT-079 (free35, SHADGT_RECORDER_B_FREE35=0: as free34): with the turn skipped (a configured FREE of 2 or 3),
/// a range bound from a region a later job made (its fill replays after the binding draw) is bound from the region
/// that make took in (kept by S12 until every lower job is recorded), or read in place where the make copied guest
/// memory: what that make's copy reads when it runs.
inline bool Free35On() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_FREE35");
        return FreeConfigured() >= 2 && !(env && env[0] == '0');
    }();
    return on;
}
/// FEAT-SGT-079 (free36, SHADGT_RECORDER_B_FREE36=0: as free35): a lower job's make that takes in a region a later
/// job made (free22) copies guest memory over the pages of that make's sources the CPU wrote and the later region
/// took, which the sources never saw (see MakeRegion).
inline bool Free36On() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_FREE36");
        return FreeConfigured() >= 2 && !(env && env[0] == '0');
    }();
    return on;
}
/// FEAT-SGT-079 (free37): three parts, each on at FREE=2 or 3 and off with its own switch =0.
inline bool Free37Part(const char* name) {
    const char* env = std::getenv(name);
    return FreeConfigured() >= 2 && !(env && env[0] == '0');
}
/// free37 (SHADGT_RECORDER_B_FREE37_OWN=0: as free36): a read whose make would take in a region a later job made is
/// bound to a buffer of its own, filled as of its job; the later region stays in the map.
inline bool Free37OwnOn() {
    static const bool on = Free37Part("SHADGT_RECORDER_B_FREE37_OWN");
    return on;
}
/// free37 (SHADGT_RECORDER_B_FREE37_TAKE=0: as free36): a use at job J of a region whose CPU-written pages a later
/// job took copies them in again in J's own list.
inline bool Free37TakeOn() {
    static const bool on = Free37Part("SHADGT_RECORDER_B_FREE37_TAKE");
    return on;
}
/// free37 (SHADGT_RECORDER_B_FREE37_FILLS=0: as free36): a partial fill from a drawn target's start, older than its
/// last write, is recorded at its own job like free32's whole fills (not left out).
inline bool Free37FillsOn() {
    static const bool on = Free37Part("SHADGT_RECORDER_B_FREE37_FILLS");
    return on;
}
/// FEAT-SGT-079 (free39, SHADGT_RECORDER_B_FREE39=0: as free38): a dispatch that clears a CMASK/HTILE opens its list
/// before it notes the clear, so the clear goes to the sequencer as a marker at its job; with no list open it was set
/// at once, in arrival order ("set with no ring", must be 0), where a lower job's pass begin replayed later took it.
inline bool Free39On() {
    static const bool on = Free37Part("SHADGT_RECORDER_B_FREE39");
    return on;
}
/// free39 (SHADGT_RECORDER_B_FREE39_REUSED=0: as free38): a picture a job retired from lookups in its frame (FIX-154's
/// larger target, an image write over a remembered fill, a write over a kept picture) is still found by the lookups of
/// lower jobs: in job order they come before the retirement. An unmap still retires it for every job.
inline bool Free39ReusedOn() {
    static const bool on = Free37Part("SHADGT_RECORDER_B_FREE39_REUSED");
    return on;
}
/// FEAT-SGT-079 (free40, SHADGT_RECORDER_B_FREE40_RUNS=0: as free39): a region page a later job's refresh copied by
/// changed runs only (its other bytes are the GPU's) has those runs copied in again from guest memory by a lower job's
/// use, as free37 does for pages copied whole.
inline bool Free40RunsOn() {
    static const bool on = Free37Part("SHADGT_RECORDER_B_FREE40_RUNS");
    return on;
}
/// free40 (SHADGT_RECORDER_B_FREE40_MIRROR=0: as free39): a lower job's bind of a mirror whose dirty pages a later job
/// took (free34 read it in place) binds the mirror, with the pages later jobs took and those still due copied in from
/// guest memory in its own list. A mirror a later job made is still read in place.
inline bool Free40MirrorOn() {
    static const bool on = Free37Part("SHADGT_RECORDER_B_FREE40_MIRROR");
    return on;
}
/// FEAT-SGT-079 (free32): the second half (an older fill recorded at its job, not left out); off with FREE32=1.
inline bool Free32OlderOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_FREE32");
        return Free32On() && !(env && env[0] == '1');
    }();
    return on;
}
/// free27: why a new list in a draw without `mutex` took it after all.
enum FreeBeginReason : std::uint8_t {
    BeginWritebacks, ///< write-backs queued (shared or this context's) or due: the opening barrier flushes them
    BeginMirrors,    ///< mirrors pending: made behind the opening barrier (MakePendingMirrors)
    BeginRing,       ///< not this context's own ring yet (made here), or a shared ring (a third context on)
    BeginOther,      ///< Intel's direct list, GPU timing (diagnosis), the second-recorder tag count
    BeginReasons
};
static_assert(BeginReasons == 4, "free27: FreePhase::begin_take has one count per reason");
inline constexpr std::array<const char*, BeginReasons> kBeginNames{"write-backs queued or due", "mirrors pending",
                                                                   "ring not its own", "other"};
/// FEAT-SGT-079 (free21): why a draw at its bindings' end takes `mutex` there (FREE_DEPTH=2), the first that
/// holds, in this order; a draw with none goes on without it (the marks, hard ordered bits and sites stay).
enum FreeTailReason : std::uint8_t {
    TailRebind,    ///< passed over by a map change (bound again under `mutex`)
    TailHud,       ///< a HUD draw, the HUD batch open, the HUD layer (temporal.hud_batch_open and its lists)
    TailIndirect,  ///< an indirect draw
    TailDisplay,   ///< a display, wide or composition target or mode (FEAT-GT7-204, WIDE-*, DLSS-GT7-001, FSR)
    TailPrepared,  ///< a prepared draw (its own bookkeeping, PERF-GTS-398)
    TailWrites,    ///< writes memory or storage images (GpuWrote, region write-back, QueueWriteback)
    TailFeedback,  ///< samples one of its targets (feedback layouts, the depth snapshot, views_mutex walks)
    TailLds,       ///< tessellation LDS emulation or a list with LDS readers (the owned-handles walk)
    TailRuntime,   ///< the parallel runtime, frame dumps, traces, checkpoints, one-off watches
    TailSamples,   ///< multi-sample targets or sample-position pipelines (written_locations, SampleLocationPattern)
    TailOcclusion, ///< an open occlusion book, pending copies or a predicate (FIX-SGT-314)
    TailReasons
};
inline constexpr std::array<const char*, TailReasons> kFreeTailNames{
    "map change", "HUD", "indirect", "display/wide/composition", "prepared", "memory writes", "feedback", "LDS",
    "runtime/dump/trace", "samples", "occlusion"};
/// free21: points in the tail where a draw that went on takes `mutex` itself (FreeTake at the point).
enum FreeTailPoint : std::uint8_t {
    PointOcclusion, PointPartSync, PointReport, PointRewrite, PointProbe, PointSplice, PointCount
};
inline constexpr std::array<const char*, PointCount> kFreeTailPointNames{
    "occlusion book", "part sync (held versions)", "report due", "volume rewrite ended", "probe or strip (diagnosis)",
    "list run or GPU fed (ChunkFlushCheck)"};
/// free7: the first fall-back of a phase: cause << 8 | point (mark, bit or site), and the kind of
/// thread holding `mutex` then (g_holder_kind); taken by the phase line.
inline std::atomic<std::uint32_t> g_free_fallback_at{~0u};
inline std::atomic<std::uint8_t> g_free_fallback_holder{0xff};
/// free4 counts: [0] draws opened (ran without `mutex`), [1..4] of them took it at a free mark /
/// a hard ordered bit / a mutex-only site / a main-ring command, [5] reached their end without
/// it, [6] gave up after 1 s and went on without it, [7] stayed locked (a mapping change or the
/// present path wanted them out), [8] lock wait ticks at those points, [9] gate waits timed out.
inline std::array<std::atomic<std::uint64_t>, 10> g_free_esc{};
/// free4: draws running without `mutex` now, and threads that want none to (mapping changes, the
/// present path). Both seq_cst: a draw counts itself, then looks at the gate; a gate is raised,
/// then waits for the count.
inline std::atomic<std::uint32_t> g_free_running{0};
inline std::atomic<std::uint32_t> g_free_gate{0};
/// FEAT-SGT-079 (free49, SHADGT_RECORDER_B_RUNNING_SLOTS=1; off by default): the draws running without `mutex`
/// counted per recorder slot, each on a line of its own, not in g_free_running (one line every recorder wrote
/// twice a draw). Counters, not flags: threads past the last slot share it. The gate sums the slots; both sides
/// stay seq_cst (a draw counts itself, then looks at the gate; a gate is raised, then reads every slot).
inline bool RunningSlotsOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_RUNNING_SLOTS");
        return env && env[0] == '1';
    }();
    return on;
}
struct alignas(64) RunningSlot {
    std::atomic<std::uint32_t> n{0};
};
inline std::array<RunningSlot, kFreeRecorders> g_free_running_slots{};
inline void FreeRunningAdd(std::uint32_t slot) {
    if (RunningSlotsOn()) {
        g_free_running_slots[slot].n.fetch_add(1);
    } else {
        g_free_running.fetch_add(1);
    }
}
inline void FreeRunningSub(std::uint32_t slot) {
    if (RunningSlotsOn()) {
        g_free_running_slots[slot].n.fetch_sub(1);
    } else {
        g_free_running.fetch_sub(1);
    }
}
/// FEAT-SGT-079 (free49, LOCKTIME=1 only): an opened draw's preamble (from its take of `mutex` to Open), by
/// recorder slot: the take every level-3 draw still makes.
struct alignas(64) PreambleTime {
    std::atomic<std::uint64_t> ticks{0}, draws{0};
};
inline std::array<PreambleTime, kFreeRecorders> g_preamble{};
/// FEAT-SGT-079 (free50, OPEN_EARLY): this thread's draw was opened at its start and has not reached the Open
/// point yet: only then does a preamble step take `mutex` (PreambleTake).
inline thread_local bool t_free_early = false;
/// free50 (LOCKTIME=1 only): the early draws' preamble takes by step (PreambleStep).
enum PreambleStep : std::uint8_t {
    PreArena, PreSidecar, PreDueOps, PreFilter, PrePrepared, PreBacklog, PreNotOpened, PreDealRetires,
    PreDealGate, PreDealContext, PreDealRule, PreDealLeave, PreGateSplice, PreAheadBooks, PreambleSteps
};
inline std::array<std::atomic<std::uint64_t>, PreambleSteps> g_preamble_take{};
/// FEAT-SGT-079 (free49, LOCKTIME=1 only): a recorder's graphics pipeline by the way it was found: [0] the
/// command thread's selection (no lookup lock), [1] the shared lookup of built pipelines (the lookup lock
/// shared), [2] the full lookup (exclusive); the deal's affinity, chunks: [3] its owner was the cost's pick,
/// [4] kept on its owner against the cost's pick, [5] moved (its owner too far ahead), [6] no earlier entry.
inline std::array<std::atomic<std::uint64_t>, 7> g_pipe_path{};
/// FEAT-SGT-079 (free51, LOCKTIME=1 only): the deal's affinity, why a chunk found no entry: the slot empty,
/// another tag in it, an entry of this frame, or one too old.
enum AffinityMiss : std::uint8_t { AffinityEmpty, AffinityOtherTag, AffinitySameFrame, AffinityOld, AffinityMisses };
inline std::array<std::atomic<std::uint64_t>, AffinityMisses> g_affinity_miss{};
/// The draws running without `mutex` now (either way of counting).
inline std::uint32_t FreeRunning() {
    if (!RunningSlotsOn()) return g_free_running.load();
    std::uint32_t sum = 0;
    for (const auto& s : g_free_running_slots) sum += s.n.load();
    return sum;
}
/// free4: the levels the frames of a LOCKTIME window ran at (bit per level; the report takes it).
inline std::atomic<std::uint32_t> g_free_levels_seen{0};
/// free4: the draw on this thread takes `mutex` now and keeps it to its end. free7: it waits as
/// long as it takes; past 10 s the level falls back to 1 until the phase ends (FreeFrame resumes
/// it), and only a draw holding a map lock (a lock-order fault) goes on without it.
inline void FreeEscalate(std::uint32_t cause, std::uint32_t at = ~0u) {
    FreeHold& h = t_free;
    if (!h.m || h.held) return;
    const bool timed = Timed(); // free30: the counts and clocks below only with LOCKTIME=1
    const std::uint64_t from = timed ? Ticks() : 0;
    // free6: the phase line's counts (`at`: the mark, hard bit or site, by cause).
    FreePhase& ph = g_free_phase;
    if (timed) {
        ph.free_ticks[h.rec].fetch_add(from - h.from, std::memory_order_relaxed);
        ph.cls[cause & 3].fetch_add(1, std::memory_order_relaxed);
        if (cause == 0 && at < FreeReads) ph.by_read[at].fetch_add(1, std::memory_order_relaxed);
        if (cause == 1 && at < OrdBits) ph.by_bit[at].fetch_add(1, std::memory_order_relaxed);
        if (cause == 2 && at < 64) ph.by_site[at].fetch_add(1, std::memory_order_relaxed);
    }
    const std::uint32_t leaf = t_free_leaf;
    if (timed && leaf != 0 && FreeLeafCheck()) g_free_leaf[0].fetch_add(1, std::memory_order_relaxed); // free7
    // FEAT-SGT-079 (free26): any leaf lock held here is counted, and the wait below is the timed one.
    const std::uint32_t leaves = t_leaf_mask | (leaf != 0 ? 1u << LeafMap : 0u);
    if (timed && leaves != 0) [[unlikely]] NoteLeafTake(leaves, cause, at);
    // free8: the stop rule's asker counts a draw waiting here as at rest (it touches nothing until
    // it holds `mutex`, which the asker holds): set for the wait, cleared once it holds `mutex`.
    // Not when it holds a map lock (the fault case below): it is not at rest then. Askers hold
    // `mutex` to their stop's end (TurnStop takes it first), so none can see the flag still set
    // after this draw has `mutex`.
    if (t_free_waiting && leaves == 0) t_free_waiting->store(1, std::memory_order_seq_cst);
    SetWhere(AtFreeWait, (cause & 3) << 8 | (at & 0xff)); // FEAT-SGT-079 (free19): the hang report
    bool got = h.m->try_lock();
    bool long_wait = false;
    if (!got) {
        // free8: a short spin, then a plain blocking acquire. free7's try-and-yield loop (to see
        // 1 s and 10 s go by) handed `mutex` over slowly: a yielding waiter loses its time slice,
        // and the holder takes `mutex` back first. The 1 s and 10 s counts are taken when the
        // acquire returns. Only a draw holding a map lock (a lock-order fault, counted, must be 0)
        // keeps the timed loop: its holder may wait for that lock, so it must be able to stop.
        for (std::uint32_t spins = 0; spins < 256 && !(got = h.m->try_lock()); ++spins) _mm_pause();
        if (!got && leaves == 0) {
            const auto start = std::chrono::steady_clock::now();
            h.m->lock();
            got = true;
            if (t_free_waiting) t_free_waiting->store(0, std::memory_order_seq_cst);
            const auto waited = std::chrono::steady_clock::now() - start;
            if (waited >= std::chrono::seconds{1}) g_free_esc[6].fetch_add(1, std::memory_order_relaxed);
            long_wait = waited >= std::chrono::seconds{10};
        } else if (!got) {
            const auto start = std::chrono::steady_clock::now();
            for (std::uint32_t spins = 1; !(got = h.m->try_lock()); ++spins) {
                std::this_thread::yield();
                if ((spins & 63) == 0 && std::chrono::steady_clock::now() - start >= std::chrono::seconds{10}) break;
            }
        }
    }
    if (t_free_waiting) t_free_waiting->store(0, std::memory_order_seq_cst);
    if (timed) g_free_esc[1 + (cause & 3)].fetch_add(1, std::memory_order_relaxed);
    if (!got || long_wait) {
        std::uint32_t none = ~0u;
        if (g_free_fallback_at.compare_exchange_strong(none, (cause & 3) << 8 | (at & 0xff), std::memory_order_relaxed)) {
            g_free_fallback_holder.store(g_holder_kind.load(std::memory_order_relaxed), std::memory_order_relaxed);
        }
        g_free_phase.fallbacks.fetch_add(1, std::memory_order_relaxed);
        FreeFallback(1);
        // Written by the waiting thread (free8: once it holds `mutex`, or gives up holding a map lock).
        std::fprintf(stderr,
                     "[FEAT-SGT-079 free8] a draw without `mutex` waited 10 s or more for it at cause %u point %u "
                     "(free read / ordered bit / site number; map locks held %u, free26 leaf locks %#x); %s\n",
                     cause & 3, at & 0xff, leaf, leaves, got ? "it holds it now" : "goes on without it");
        std::fflush(stderr);
        if (!got) {
            // A map lock (free26: or another leaf lock) held here (a lock-order fault, must be 0): the holder may wait for it, so
            // waiting on could never end. Counted; the rest of this draw goes on without `mutex`.
            g_free_leaf[1].fetch_add(1, std::memory_order_relaxed);
            h.m = nullptr;
            return;
        }
    }
    h.held = true;
    SetWhere(AtFreeHeld, (cause & 3) << 8 | (at & 0xff)); // FEAT-SGT-079 (free19)
    ThreadState& s = t_state;
    const std::uint64_t now = timed ? Ticks() : 0;
    if (timed) {
        g_free_esc[8].fetch_add(now - from, std::memory_order_relaxed);
        if (s.slot && s.in_job) {
            Add(s.slot->wait[1][SiteDraw], now - from);
            s.job_wait += now - from;
        }
    }
    if (s.depth++ == 0) {
        s.hold_kind = s.slot ? s.kind : std::uint8_t{KindOther};
        g_holder_kind.store(s.hold_kind, std::memory_order_relaxed);
        s.hold_start = now;
        s.hold_site = SiteDraw;
        s.phase_last = now;
    }
}
/// free4: a mapping change or the present path: no draw runs without `mutex` while this is held
/// (taken before `mutex`, so a draw that must still take it can). Waits up to 1 s for those running.
class FreeGate {
public:
    FreeGate() {
        if (FreeConfigured() != 3) return;
        on = true;
        g_free_gate.fetch_add(1);
        const std::uint32_t own = t_free_open ? 1u : 0u; // a draw that comes here itself is not waited for
        if (FreeRunning() <= own) return; // free49: summed over the slots with RUNNING_SLOTS
        WhereScope where{AtGateWait}; // FEAT-SGT-079 (free19)
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{1};
        while (FreeRunning() > own) {
            if (std::chrono::steady_clock::now() >= until) {
                g_free_esc[9].fetch_add(1, std::memory_order_relaxed);
                timed_out = true; // free8
                break;
            }
            std::this_thread::yield();
        }
    }
    ~FreeGate() {
        if (on) g_free_gate.fetch_sub(1);
    }
    FreeGate(const FreeGate&) = delete;
    FreeGate& operator=(const FreeGate&) = delete;
    /// free8: the wait gave up with draws still running without `mutex`.
    bool TimedOut() const {
        return timed_out;
    }

private:
    bool on = false;
    bool timed_out = false;
};

/// The watchdog: `progress` (jobs ended, all owners) is read every 250 ms; with no change for 5 s
/// the where words are printed once, and again only after progress resumed. `extra` adds the
/// caller's own state to the report (may be null). Started once.
inline void StartHangWatch(std::uint64_t (*progress)(), void (*extra)()) {
    if (!WhereOn() || !progress) return;
    static std::atomic<bool> started{false};
    if (started.exchange(true)) return;
    std::thread([progress, extra] {
        // Ticks per ms, measured once.
        const std::uint64_t t0 = Ticks();
        const auto c0 = std::chrono::steady_clock::now();
        std::this_thread::sleep_for(std::chrono::milliseconds{100});
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - c0).count();
        const double per_ms = ms > 0 ? double(Ticks() - t0) / ms : 1.0;
        std::uint64_t last = progress();
        auto changed = std::chrono::steady_clock::now();
        bool reported = false;
        std::uint32_t reports = 0;
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds{250});
            const std::uint64_t now_jobs = progress();
            const auto now = std::chrono::steady_clock::now();
            if (now_jobs != last) {
                last = now_jobs;
                changed = now;
                reported = false;
                continue;
            }
            if (reported || now - changed < std::chrono::seconds{5} || reports >= 8) continue;
            reported = true;
            ++reports;
            const std::uint64_t ticks = Ticks();
            std::fprintf(stderr,
                         "[FEAT-SGT-079 free19] hang report: no job ended for 5 s (jobs ended %llu); `mutex` holder "
                         "kind %u (0 other, 1 recorder, 2 sequencer, 3 mapping, 4 none known); threads with no slot %u. "
                         "Threads (where, detail, ms in it):\n",
                         static_cast<unsigned long long>(now_jobs), unsigned(g_holder_kind.load(std::memory_order_relaxed)),
                         unsigned(g_where_count.load(std::memory_order_relaxed) > kWhereSlots
                                      ? g_where_count.load(std::memory_order_relaxed) - kWhereSlots
                                      : 0u));
            const std::uint32_t n = std::min(g_where_count.load(std::memory_order_relaxed), kWhereSlots);
            for (std::uint32_t i = 0; i < n; ++i) {
                const WhereSlot& w = g_where[i];
                const std::uint32_t word = w.word.load(std::memory_order_relaxed);
                const std::uint64_t since = w.since.load(std::memory_order_relaxed);
                const std::uint32_t at = word >> 24;
                std::string held; // FEAT-SGT-079 (free26): the leaf locks it holds
                const std::uint32_t leaf_mask = w.leaves.load(std::memory_order_relaxed);
                for (std::uint32_t l = 0; l < LeafLocks; ++l) {
                    if (leaf_mask >> l & 1) held += std::string(held.empty() ? "; holding leaf locks: " : ", ") + kLeafNames[l];
                }
                std::fprintf(stderr, "[FEAT-SGT-079 free19]   %-40s %s, detail %#x, %.0f ms%s\n", w.name.data(),
                             at < AtCount ? kWhereNames[at] : "?", word & 0xffffff,
                             since && ticks > since ? double(ticks - since) / per_ms : 0.0, held.c_str());
            }
            // free20: the sequencer's last command function, module-relative (symbolize with the pdb).
            {
                const auto exec = reinterpret_cast<std::uintptr_t>(g_seq_now.exec.load(std::memory_order_relaxed));
#ifdef _WIN32
                const auto base = reinterpret_cast<std::uintptr_t>(&__ImageBase);
#else
                const std::uintptr_t base = 0;
#endif
                std::fprintf(stderr,
                             "[FEAT-SGT-079 free20]   the sequencer's last command: module+%#llx (raw %#llx); its last "
                             "list: owner %llu, jobs %llu-%llu\n",
                             static_cast<unsigned long long>(exec >= base ? exec - base : 0),
                             static_cast<unsigned long long>(exec),
                             static_cast<unsigned long long>(g_seq_now.owner.load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(g_seq_now.first.load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(g_seq_now.last.load(std::memory_order_relaxed)));
            }
            if (extra) extra();
            std::fflush(stderr);
        }
    }).detach();
}

inline void MarkFreeCandidate(bool draw) {
    if (!FreeOn()) return;
    ThreadState& s = t_state;
    if (s.in_job) s.free_cand = draw;
}
inline void NoteFreeRead(FreeRead what) {
    if (!FreeOn()) return;
    ThreadState& s = t_state;
    if (s.in_job && s.free_cand) s.free_reads |= std::uint64_t{1} << what;
    // free4: a draw without `mutex` takes it here (our own view checks do not need it). free7: nor
    // a live index read under the map lock (its writers hold the lock exclusively), which must not
    // take `mutex` there (the lock order is `mutex`, then the map lock).
    if (t_free.m && !t_free.held && ((std::uint64_t{1} << what) & kFreeCheckOnly) == 0) [[unlikely]] {
        if (t_free_leaf != 0 && ((std::uint64_t{1} << what) & kFreeUnderMap) != 0) return;
        FreeEscalate(0, what);
    }
}
/// free6: a point where a draw without `mutex` takes it (counted by point on the phase line; not
/// a free1 mark). Nothing else is held there: FreeEscalate's 1 s try must not wait behind a leaf lock.
inline void FreeTake(FreeRead what) {
    if (t_free.m && !t_free.held) [[unlikely]] FreeEscalate(0, what);
}
/// FEAT-SGT-079 (free50): an early-opened draw's preamble step that needs `mutex` takes it here (a take point,
/// FreePreamble); counted by step when timed. Nothing for any other draw (the step runs under `mutex` there).
inline void PreambleTake(PreambleStep step) {
    if (!t_free_early || !t_free.m || t_free.held) return;
    if (Timed()) g_preamble_take[step].fetch_add(1, std::memory_order_relaxed);
    FreeEscalate(0, FreePreamble);
}
/// free21: a draw in its stretch without `mutex` takes it at a tail point of its own (counted by point).
inline void FreeTakeAt(FreeTailPoint point) {
    if (t_free.m && !t_free.held) [[unlikely]] {
        if (Timed()) g_free_phase.tail_point[point].fetch_add(1, std::memory_order_relaxed); // free30
        FreeEscalate(0, FreeBindTail);
    }
}
/// FEAT-SGT-079 (free18): the calling draw runs in its stretch without `mutex` now.
inline bool FreeStretchNow() {
    return t_free.m && !t_free.held;
}
/// free7: a view's check about to read the live index from a draw without `mutex` holding no map
/// lock: it takes the map lock shared around the read (the index is rebuilt under it).
inline bool FreeCheckNeedsMap() {
    return t_free.m && !t_free.held && t_free_leaf == 0;
}
/// free7: buffer_map_mutex. Taken exclusively (an index change: work), a draw without `mutex`
/// takes `mutex` first (FreeMapWrite), so the order stays `mutex`, then the map lock; either mode
/// counts in t_free_leaf while held, so a take point reached under it is seen (FreeEscalate).
class LeafSharedMutex {
public:
    void lock() {
        FreeTake(FreeMapWrite);
        const std::uint32_t where_before = SetWhere(AtMapWait, 1); // FEAT-SGT-079 (free19): the hang report
        m.lock();
        RestoreWhere(where_before);
        ++t_free_leaf;
    }
    bool try_lock() {
        FreeTake(FreeMapWrite);
        if (!m.try_lock()) return false;
        ++t_free_leaf;
        return true;
    }
    void unlock() {
        --t_free_leaf;
        m.unlock();
    }
    void lock_shared() {
        const std::uint32_t where_before = SetWhere(AtMapWait, 2); // FEAT-SGT-079 (free19): the hang report
        m.lock_shared();
        RestoreWhere(where_before);
        ++t_free_leaf;
    }
    bool try_lock_shared() {
        if (!m.try_lock_shared()) return false;
        ++t_free_leaf;
        return true;
    }
    void unlock_shared() {
        --t_free_leaf;
        m.unlock_shared();
    }

private:
    std::shared_mutex m;
};

/// A recorder's job, around its work.
class JobScope {
public:
    JobScope() {
        if (!On() || !Register(KindRecorder)) return;
        ThreadState& s = t_state;
        s.in_job = true; // free30: what NoteOrdered and the free hold need; the rest is Timed's
        active = true;
        if (!Timed()) return;
        start = Ticks();
        s.job_start = start;
        // FEAT-SGT-079 (ordered1): this job's classification starts empty.
        s.job_bits = 0;
        s.scope_bits = 0;
        s.job_kinds = 0;
        s.job_sites = 0;
        s.emit_bits = s.pipe_bits = 0;
        s.job_wait = 0;
        s.hard_seen = s.book_seen = s.emitted = false; // FEAT-SGT-079 (views2)
        s.free_cand = false, s.free_reads = 0, s.first_bit = 0xff, s.first_phase = Phases; // FEAT-SGT-079 (free1)
        for (std::uint32_t p = 0; p < Phases; ++p) s.job_phase[p] = s.slot->phase[p].load(std::memory_order_relaxed);
        Enter(g_jobs, 2, start);
    }
    ~JobScope() {
        if (!active) return;
        if (start == 0) { // free30: not timed
            t_state.in_job = false;
            return;
        }
        const std::uint64_t now = Ticks();
        Leave(g_jobs, 2, now, start);
        ThreadState& s = t_state;
        s.in_job = false;
        Add(s.slot->t[InJob], now - start);
        Add(s.slot->jobs, 1);
        Add(s.slot->clock_reads, 2);
        Add(s.slot->shared_ops, 2);
        Classify(s, now - start);
    }
    JobScope(const JobScope&) = delete;
    JobScope& operator=(const JobScope&) = delete;

private:
    /// FEAT-SGT-079 (ordered1): the job by kind and class, with the same ticks InJob took (so the
    /// classes add up to `jobs` and InJob exactly), net of its lock and stop waits.
    static void Classify(ThreadState& s, std::uint64_t took) {
        OrderedCounts& o = s.slot->ord;
        const std::uint32_t kinds = s.job_kinds;
        const std::uint32_t row = kinds == 0 ? JobKindBits
                                  : (kinds & (kinds - 1)) != 0 ? JobKindBits + 1
                                                               : std::uint32_t(std::countr_zero(kinds));
        const std::uint32_t cls = (s.job_bits & kOrdHard) ? 2 : s.job_bits ? 1 : 0;
        Add(o.jobs[row * kOrdClasses + cls], 1);
        Add(o.ticks[row * kOrdClasses + cls], took);
        Add(o.net[row * kOrdClasses + cls], took > s.job_wait ? took - s.job_wait : 0);
        if (cls == 2 && (s.job_bits & kOrdHard & ~kOrdRecorded) == 0) {
            Add(o.recorded_only[0], 1);
            Add(o.recorded_only[1], took);
            Add(o.recorded_only[2], took > s.job_wait ? took - s.job_wait : 0);
        }
        for (std::uint32_t p = 0; p < Phases; ++p) {
            const std::uint64_t now = s.slot->phase[p].load(std::memory_order_relaxed);
            if (now != s.job_phase[p]) Add(o.phase[cls * Phases + p], now - s.job_phase[p]);
        }
        for (std::uint32_t b = s.job_bits; b != 0; b &= b - 1) {
            const std::uint32_t k = std::countr_zero(b);
            Add(o.bit_jobs[k], 1);
            Add(o.bit_ticks[k], took);
        }
        for (std::uint32_t b = s.emit_bits; b != 0; b &= b - 1) Add(o.emit_jobs[std::countr_zero(b)], 1);
        for (std::uint32_t b = s.pipe_bits; b != 0; b &= b - 1) Add(o.pipe_jobs[std::countr_zero(b)], 1);
        for (std::uint64_t b = s.job_sites; b != 0; b &= b - 1) Add(o.scope_jobs[std::countr_zero(b)], 1);
        Add(o.notes, 4 + Phases);
        g_job_emit[std::size_t(s.slot - g_slots.data())][s.emitted ? 1 : 0].fetch_add(1, std::memory_order_relaxed); // views2
        if (FreeOn()) ClassifyFree(s, cls, took); // FEAT-SGT-079 (free1)
    }
    static void ClassifyFree(const ThreadState& s, std::uint32_t cls, std::uint64_t took) {
        FreeCounts& f = g_free;
        const auto add = [](std::atomic<std::uint64_t>& c, std::uint64_t v) { c.fetch_add(v, std::memory_order_relaxed); };
        const std::uint64_t net = took > s.job_wait ? took - s.job_wait : 0;
        const std::size_t slot = std::size_t(s.slot - g_slots.data()) & 15;
        add(f.all_jobs, 1), add(f.all_net, net), add(f.slot_all[slot], net);
        const bool draw_only = s.job_kinds == (1u << JobDraw);
        if (draw_only && !s.free_cand) add(f.draw_only_not_cand, 1);
        if (cls == 2 && (s.job_bits & kOrdHard & ~kOrdRecorded) == 0) {
            add(f.ro_jobs, 1), add(f.ro_net, net);
            if (s.job_bits & (1u << OrdGlobalBarrier)) add(f.ro_gb_jobs, 1), add(f.ro_gb_net, net);
        }
        if (!s.free_cand) return;
        add(f.cand_jobs, 1), add(f.cand_net, net);
        if (draw_only) add(f.cand_draw_only, 1);
        add(f.cls_jobs[cls], 1), add(f.cls_net[cls], net);
        if (cls == 2) {
            if (s.first_bit < OrdBits) add(f.hard_bit[s.first_bit], 1);
            add(f.hard_phase[s.first_phase <= Phases ? s.first_phase : Phases], 1);
            return;
        }
        const std::uint64_t sites = s.job_sites & g_free_site_mask.load(std::memory_order_relaxed);
        for (std::uint64_t b = sites; b != 0; b &= b - 1) add(f.site_jobs[std::countr_zero(b)], 1);
        for (std::uint64_t b = s.free_reads; b != 0; b &= b - 1) add(f.read_jobs[std::countr_zero(b)], 1);
        const std::uint64_t reads = s.free_reads & ~kFreeCheckOnly; // FEAT-SGT-079 (free3)
        if (sites != 0 || reads != 0) {
            add(f.touched_jobs, 1), add(f.touched_net, net);
        } else {
            add(f.clean_jobs, 1), add(f.clean_net, net), add(f.slot_clean[slot], net);
        }
        for (std::uint32_t k = 1; k < 5; ++k) {
            if (sites == 0 && (reads & ~kFreeBatchMask[k]) == 0) {
                add(f.excl_jobs[k], 1), add(f.excl_net[k], net);
            }
        }
        const std::uint64_t hard_reads = reads & ~kFreeEasy;
        if (sites == 0 && hard_reads == 0) {
            add(f.easy_jobs, 1), add(f.easy_net, net), add(f.slot_easy[slot], net);
        } else if (std::popcount(sites) + std::popcount(hard_reads) == 1) {
            if (sites) {
                add(f.sole_site[std::countr_zero(sites)], 1), add(f.sole_site_net[std::countr_zero(sites)], net);
            } else {
                add(f.sole_read[std::countr_zero(hard_reads)], 1), add(f.sole_read_net[std::countr_zero(hard_reads)], net);
            }
        }
    }

    std::uint64_t start = 0;
    bool active = false; ///< free30: the job state was set (timed or not)
};

/// FEAT-SGT-079 (views2): where in its job a recorder's first hard bit, and its first book bit (a
/// hard bit that is no recorded GPU work), were set: [book][innermost phase, Phases: none][a
/// command recorded into its own ring before it in the job].
inline std::array<std::atomic<std::uint64_t>, 2 * (Phases + 1) * 2> g_first_hard{};
inline std::array<std::atomic<std::uint64_t>, 2 * OrdBits> g_first_bit{}; ///< [book][bit]
/// FEAT-SGT-079 (stamps1): GlobalBarrierWith in a job: [0] skipped as a repeat (PERF-SGT-447), [1]
/// recorded. The ordered1 bit is set on entry either way.
inline std::array<std::atomic<std::uint64_t>, 2> g_global_barrier{};
inline void NoteGlobalBarrier(bool recorded) {
    if (!Timed() || !t_state.in_job) return; // free30
    g_global_barrier[recorded ? 1 : 0].fetch_add(1, std::memory_order_relaxed);
}
/// FEAT-SGT-079 (views2): the recorders' rings' emit watch (set with the switch on): a command
/// recorded in this job.
inline void NoteEmit() {
    ThreadState& s = t_state;
    if (s.in_job) s.emitted = true;
}

/// FEAT-SGT-079 (ordered1): the calling thread's job did ordered work of this kind. Off, or
/// outside a recorder's job (the sequencer, game threads, job threads ahead): nothing.
/// FEAT-SGT-079 (free27): set in a scope that records only into this recorder's own list (OwnRecord).
inline thread_local bool t_own_record = false;
struct OwnRecord {
    bool saved;
    OwnRecord() noexcept : saved{t_own_record} { t_own_record = true; }
    ~OwnRecord() { t_own_record = saved; }
};
inline void NoteOrdered(OrderedBit bit) {
    if (!On()) return;
    ThreadState& s = t_state;
    if (!s.in_job) return;
    const std::uint32_t m = 1u << bit;
    // free27: GPU work recorded into this recorder's own list, which the sequencer replays at the list's place in
    // job order (OwnRecord: a new list's opening barrier), needs no `mutex`.
    if ((m & kOrdHard) != 0 && t_free.m && !t_free.held && !(t_own_record && (m & kOrdRecorded) != 0)) [[unlikely]]
        FreeEscalate(1, bit); // free4 (free6: by bit)
    if (!Timed() || !s.slot) return; // free30: what follows is the classification
    if ((m & kOrdHard) != 0 && (!s.hard_seen || (!s.book_seen && (m & kOrdRecorded) == 0))) {
        // FEAT-SGT-079 (views2): the first such bit of the job, by phase and emitted-before.
        const std::uint32_t d = s.phase_depth < s.phase_stack.size() ? s.phase_depth : std::uint32_t(s.phase_stack.size());
        const std::uint32_t p = d != 0 && s.phase_stack[d - 1] < Phases ? s.phase_stack[d - 1] : Phases;
        const auto note = [&](std::uint32_t book) {
            g_first_hard[(book * (Phases + 1) + p) * 2 + (s.emitted ? 1 : 0)].fetch_add(1, std::memory_order_relaxed);
            g_first_bit[book * OrdBits + bit].fetch_add(1, std::memory_order_relaxed);
        };
        if (!s.hard_seen) s.hard_seen = true, note(0), s.first_bit = std::uint8_t(bit), s.first_phase = std::uint8_t(p); // free1
        if (!s.book_seen && (m & kOrdRecorded) == 0) s.book_seen = true, note(1);
    }
    s.job_bits |= m;
    s.scope_bits |= m;
    ++s.events;
    // In the emit or pipeline phase anywhere on the scope stack (a barrier in a nested scope
    // during encode counts as emit).
    const std::uint32_t depth = s.phase_depth < s.phase_stack.size() ? s.phase_depth : std::uint32_t(s.phase_stack.size());
    for (std::uint32_t i = 0; i < depth; ++i) {
        const std::uint8_t p = s.phase_stack[i];
        if (p == PhaseEmit) s.emit_bits |= m;
        else if (p == PhasePipeline) s.pipe_bits |= m;
    }
    Add(s.slot->ord.bit_events[bit], 1);
    Add(s.slot->ord.notes, 1);
}

/// FEAT-SGT-079 (ordered1): the job is (also) of this kind.
inline void NoteJobKind(JobKind kind) {
    if (!Timed()) return; // free30
    ThreadState& s = t_state;
    if (s.in_job) s.job_kinds |= std::uint8_t(1u << kind);
}

/// FEAT-SGT-079 (ordered1): a DIAG-SGT-023 site entered in a job (its kind: a draw, dispatch or
/// fill total names the job's kind).
inline void NoteSite(std::uint32_t site) {
    ThreadState& s = t_state;
    if (!s.in_job || site >= 64) return;
    s.job_sites |= std::uint64_t{1} << site;
    // free4: a mutex-only site entered by a draw without `mutex`: it takes it first.
    if (t_free.m && !t_free.held && ((g_free_site_mask.load(std::memory_order_relaxed) >> site) & 1) != 0) [[unlikely]] {
        FreeEscalate(2, site); // free6: by site
    }
}

/// FEAT-SGT-079 (ordered1): the ordered bits set between Begin and Finish (nested scopes see
/// their own; the outer one sees them too).
struct OrderedWatch {
    std::uint32_t saved = 0;
    bool on = false;
    void Begin() {
        ThreadState& s = t_state;
        if (!s.in_job) return;
        on = true;
        saved = s.scope_bits;
        s.scope_bits = 0;
    }
    /// The bits set since Begin (0: none, or not in a job).
    std::uint32_t Finish() {
        if (!on) return 0;
        on = false;
        ThreadState& s = t_state;
        const std::uint32_t bits = s.scope_bits;
        s.scope_bits = saved | bits;
        return bits;
    }
};

/// FEAT-SGT-079 (ordered1): a LayersRewritten outcome (0 read only, 1 checked, 2 marked stale).
inline void NoteLayer(std::uint32_t outcome) {
    ThreadState& s = t_state;
    if (!Timed() || !s.slot || outcome >= kLayerOutcomes) return; // free30
    Add(s.slot->ord.layer[outcome], 1);
}

/// FEAT-SGT-079 (ordered1): a binding-repeat count. FEAT-SGT-079 (views1): global, the pushes run on the binder
/// thread too, which is in no job and has no slot.
inline std::array<std::atomic<std::uint64_t>, Repeats> g_repeat{};
inline void NoteRepeat(Repeat what, std::uint64_t n) {
    if (Timed()) g_repeat[what].fetch_add(n, std::memory_order_relaxed); // free30: read only by the LOCKTIME lines
}

/// The renderer's `mutex` (a recursive mutex: a site that is another lock does not compile),
/// taken for the scope as std::scoped_lock takes it; timed when on.
class Lock {
    using Mutex = std::recursive_mutex;

public:
    Lock(Mutex& mutex, Site site) : m{mutex} {
        if (!On()) {
            m.lock();
            return;
        }
        Acquire(site);
    }
    ~Lock() {
        if (timed) Release();
        m.unlock();
    }
    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;

private:
    void Acquire(Site site) {
        ThreadState& s = t_state;
        timed = true;
        if (s.depth++ != 0) {
            m.lock(); // a nested hold: only the outermost one is timed
            return;
        }
        // The holder's kind for this hold: a slot's own kind, else mapping or other by the site.
        s.hold_kind = s.slot ? s.kind : site == SiteMapping ? std::uint8_t{KindMapping} : std::uint8_t{KindOther};
        if (!Timed()) [[likely]] { // free30: the hold's depth only (the free hold reads it); no clock, no count
            m.lock();
            return;
        }
        const std::uint64_t from = Ticks();
        std::uint64_t got = from;
        where_before = SetWhere(AtMutexWait, site); // FEAT-SGT-079 (free19): the hang report
        if (!m.try_lock()) {
            const std::uint8_t holder = g_holder_kind.load(std::memory_order_relaxed);
            Enter(g_waiting, 1, from);
            m.lock();
            got = Ticks();
            Leave(g_waiting, 1, got, from);
            const std::uint64_t took = got - from;
            if (Slot* me = s.slot) {
                Add(me->wait[s.in_job][site], took);
                if (s.in_job) s.job_wait += took; // ordered1: class time net of lock waits
                if (holder < Kinds) Add(me->waited_behind[holder], took);
                Add(me->waits, 1);
                Add(me->clock_reads, 1);
                Add(me->shared_ops, 2);
            } else {
                g_shared.wait[s.hold_kind].fetch_add(took, std::memory_order_relaxed);
                if (holder < Kinds) {
                    g_shared.waited_behind[s.hold_kind][holder].fetch_add(took, std::memory_order_relaxed);
                }
            }
        }
        g_holder_kind.store(s.hold_kind, std::memory_order_relaxed);
        SetWhere(AtMutexHeld, site); // FEAT-SGT-079 (free19)
        s.hold_start = got;
        s.hold_site = site;
        s.phase_last = got;
        if (s.slot) Add(s.slot->clock_reads, 1);
    }
    void Release() {
        ThreadState& s = t_state;
        if (--s.depth != 0) return;
        if (!Timed()) [[likely]] return; // free30
        const std::uint64_t now = Ticks();
        g_holder_kind.store(Kinds, std::memory_order_relaxed);
        RestoreWhere(where_before); // FEAT-SGT-079 (free19)
        const std::uint64_t held = now - s.hold_start;
        if (Slot* me = s.slot) {
            if (s.phase_depth != 0 && s.phase_depth <= s.phase_stack.size()) {
                const std::uint8_t p = s.phase_stack[s.phase_depth - 1];
                if (p < Phases) Add(me->phase[p], now - s.phase_last);
            }
            Add(me->hold[s.in_job][s.hold_site], held);
            Add(me->holds, 1);
            Add(me->clock_reads, 1);
        } else {
            g_shared.hold[s.hold_kind].fetch_add(held, std::memory_order_relaxed);
            g_shared.holds[s.hold_kind].fetch_add(1, std::memory_order_relaxed);
        }
        s.phase_last = now;
    }

    Mutex& m;
    bool timed = false;
    std::uint32_t where_before = 0; ///< FEAT-SGT-079 (free19)
};

/// FEAT-SGT-079 (free4): RecordDraw's hold. Taken as Lock takes it; Open (FREE=3, a draw in a job)
/// ends it after the preamble, and the draw runs without `mutex` until FreeEscalate takes it again,
/// to the draw's end. Not opened: exactly Lock. A gate raised (FreeGate) keeps it locked.
class FreeLock {
public:
    FreeLock(std::recursive_mutex& mutex, Site site) : m{mutex} {
        lock.emplace(mutex, site);
        if (Timed()) locked_at = Ticks(); // free49: the preamble's hold
    }
    /// FEAT-SGT-079 (free50, OPEN_EARLY): opened from the start when `early` (the caller's test: level 3, a draw
    /// in a job), unless an outer draw is open on this thread or a gate is raised: then taken as above.
    FreeLock(std::recursive_mutex& mutex, Site site, bool early, std::uint32_t rec) : m{mutex} {
        if (early && !t_free.m) {
            const std::uint32_t slot = rec < kFreeRecorders ? rec : kFreeRecorders - 1;
            FreeRunningAdd(slot);
            if (g_free_gate.load() == 0) {
                t_free = FreeHold{&m, false, slot, Timed() ? Ticks() : 0};
                t_free_open = true;
                opened = true;
                opened_at = t_free.from;
                if (Timed()) {
                    g_free_esc[0].fetch_add(1, std::memory_order_relaxed);
                    g_free_phase.opened[slot].fetch_add(1, std::memory_order_relaxed);
                    g_preamble[slot].draws.fetch_add(1, std::memory_order_relaxed); // no time under `mutex`
                }
                t_free_early = true;
                return;
            }
            FreeRunningSub(slot);
            if (Timed()) g_free_esc[7].fetch_add(1, std::memory_order_relaxed);
        }
        lock.emplace(mutex, site);
        if (Timed()) locked_at = Ticks();
    }
    /// free6: `rec`, the calling recorder's slot, for the phase line's per-recorder counts.
    void Open(std::uint32_t rec) {
        if (!lock || t_free.m) return; // a draw inside a draw keeps the outer one's state
        const std::uint32_t slot = rec < kFreeRecorders ? rec : kFreeRecorders - 1;
        FreeRunningAdd(slot); // free49
        if (g_free_gate.load() != 0) {
            FreeRunningSub(slot);
            if (Timed()) g_free_esc[7].fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (locked_at != 0) { // FEAT-SGT-079 (free49, LOCKTIME=1): the preamble under `mutex`, by slot
            g_preamble[slot].ticks.fetch_add(Ticks() - locked_at, std::memory_order_relaxed);
            g_preamble[slot].draws.fetch_add(1, std::memory_order_relaxed);
        }
        lock.reset();
        t_free = FreeHold{&m, false, slot, Timed() ? Ticks() : 0}; // free30: the clock only when timed
        t_free_open = true;
        opened = true;
        opened_at = t_free.from;
        if (Timed()) {
            g_free_esc[0].fetch_add(1, std::memory_order_relaxed);
            g_free_phase.opened[slot].fetch_add(1, std::memory_order_relaxed);
        }
    }
    /// FEAT-SGT-079 (free50): the Open point of a draw opened early. A preamble step that took `mutex` gives it
    /// back here, as Open ends today's preamble hold, unless a gate is raised (then the draw keeps it, as a draw
    /// Open leaves locked). `keep`: the draw is not opened (it keeps `mutex` to its end).
    void EarlyOpenPoint(bool keep) {
        if (!t_free_early) return;
        t_free_early = false;
        FreeHold& h = t_free;
        if (keep || !h.held || !h.m) return;
        if (g_free_gate.load() != 0) return;
        ThreadState& s = t_state;
        if (s.depth != 0 && --s.depth == 0) {
            if (Timed()) {
                const std::uint64_t now = Ticks();
                g_holder_kind.store(Kinds, std::memory_order_relaxed);
                if (Slot* me = s.slot) {
                    Add(me->hold[s.in_job][s.hold_site], now - s.hold_start);
                    Add(me->holds, 1);
                }
                s.phase_last = now;
            }
        }
        h.held = false;
        h.from = Timed() ? Ticks() : 0;
        h.m->unlock();
    }
    /// Whether the draw runs without `mutex` now.
    static bool Unlocked() {
        return t_free.m != nullptr && !t_free.held;
    }
    ~FreeLock() {
        if (!opened) return; // `lock` releases a hold never opened
        FreeHold& h = t_free;
        if (Timed()) {
            // free6: the phase line's time, from opening to the end, and without `mutex` to it.
            const std::uint64_t end = Ticks();
            g_free_phase.open_ticks[h.rec].fetch_add(end - opened_at, std::memory_order_relaxed);
            if (!h.held && h.m) {
                g_free_phase.free_ticks[h.rec].fetch_add(end - h.from, std::memory_order_relaxed);
                g_free_phase.ended_free[h.rec].fetch_add(1, std::memory_order_relaxed); // free7
            }
        }
        if (h.held) {
            ThreadState& s = t_state;
            if (s.depth != 0 && --s.depth == 0 && Timed()) { // free30: the depth always, the clock when timed
                const std::uint64_t now = Ticks();
                g_holder_kind.store(Kinds, std::memory_order_relaxed);
                if (Slot* me = s.slot) {
                    if (s.phase_depth != 0 && s.phase_depth <= s.phase_stack.size()) {
                        const std::uint8_t p = s.phase_stack[s.phase_depth - 1];
                        if (p < Phases) Add(me->phase[p], now - s.phase_last);
                    }
                    Add(me->hold[s.in_job][s.hold_site], now - s.hold_start);
                    Add(me->holds, 1);
                }
                s.phase_last = now;
            }
            m.unlock();
        } else if (h.m && Timed()) {
            g_free_esc[5].fetch_add(1, std::memory_order_relaxed);
        }
        const std::uint32_t slot = h.rec; // free49: the slot Open counted in (rec, as clamped there)
        t_free_early = false;             // free50
        t_free = FreeHold{};
        t_free_open = false;
        FreeRunningSub(slot);
        SetWhere(AtJob); // FEAT-SGT-079 (free19): the draw's end
    }
    FreeLock(const FreeLock&) = delete;
    FreeLock& operator=(const FreeLock&) = delete;

private:
    std::recursive_mutex& m;
    std::optional<Lock> lock;
    bool opened = false;
    std::uint64_t opened_at = 0; ///< free6
    std::uint64_t locked_at = 0; ///< free49 (timed only)
};

/// A DIAG-SGT-023 scope entered or left: while `mutex` is held, time goes to the innermost scope's
/// phase (exclusive of the scopes inside it); time in a scope with no phase stays "other".
inline void PhaseEnter(std::uint8_t phase) {
    ThreadState& s = t_state;
    if (!s.slot) return;
    if (s.phase_depth < s.phase_stack.size()) {
        if (s.depth != 0) {
            const std::uint64_t now = Ticks();
            if (s.phase_depth != 0 && s.phase_stack[s.phase_depth - 1] < Phases) {
                Add(s.slot->phase[s.phase_stack[s.phase_depth - 1]], now - s.phase_last);
            }
            s.phase_last = now;
            Add(s.slot->clock_reads, 1);
        }
        s.phase_stack[s.phase_depth] = phase;
    }
    ++s.phase_depth; // past the stack: counted, not stacked
}
inline void PhaseLeave() {
    ThreadState& s = t_state;
    if (!s.slot || s.phase_depth == 0) return;
    if (s.phase_depth <= s.phase_stack.size() && s.depth != 0) {
        const std::uint64_t now = Ticks();
        if (s.phase_stack[s.phase_depth - 1] < Phases) {
            Add(s.slot->phase[s.phase_stack[s.phase_depth - 1]], now - s.phase_last);
        }
        s.phase_last = now;
        Add(s.slot->clock_reads, 1);
    }
    --s.phase_depth;
}

/// The sequencer's stretches: idle (waiting for commands) and busy (replaying them).
class SeqScope {
public:
    explicit SeqScope(Bucket bucket) {
        if (WhereOn()) where_before = SetWhere(bucket == SeqBusy ? AtSeqBusy : AtSeqIdle), where_on = true; // FEAT-SGT-079 (free19)
        if (!Timed() || !Register(KindSequencer)) return; // free30
        which = bucket;
        start = Ticks();
    }
    ~SeqScope() {
        if (where_on) RestoreWhere(where_before); // FEAT-SGT-079 (free19)
        if (start == 0) return;
        Add(t_state.slot->t[which], Ticks() - start);
        Add(t_state.slot->clock_reads, 2);
    }
    SeqScope(const SeqScope&) = delete;
    SeqScope& operator=(const SeqScope&) = delete;

private:
    Bucket which = SeqIdle;
    std::uint64_t start = 0;
    std::uint32_t where_before = 0; ///< FEAT-SGT-079 (free19)
    bool where_on = false;
};

/// A coarse phase of its own (not a DIAG-SGT-023 site), marked only when the switch is on.
class PhaseScope {
public:
    explicit PhaseScope(Phase phase) {
        if (!Timed()) return; // free30
        PhaseEnter(phase);
        on = true;
    }
    ~PhaseScope() {
        if (on) PhaseLeave();
    }
    PhaseScope(const PhaseScope&) = delete;
    PhaseScope& operator=(const PhaseScope&) = delete;

private:
    bool on = false;
};

/// The sequencer's waits inside ReplayMerged: Wait() at each spin, Done() when it goes on.
struct FollowClock {
    std::uint64_t from = 0;
    std::uint32_t where_before = 0; ///< FEAT-SGT-079 (free19)
    bool where_on = false;
    void Wait() {
        if (!where_on && WhereOn()) where_before = SetWhere(AtSeqFollow), where_on = true; // FEAT-SGT-079 (free19)
        if (from == 0 && Timed() && t_state.slot) from = Ticks(); // free30
    }
    void Done() {
        if (where_on) RestoreWhere(where_before), where_on = false; // FEAT-SGT-079 (free19)
        if (from == 0) return;
        Add(t_state.slot->seq_follow, Ticks() - from);
        Add(t_state.slot->clock_reads, 2);
        from = 0;
    }
};

/// A recorder ended a run (its leave or end item): the turn goes to the other owner.
inline void NoteRun() {
    if (Timed() && t_state.slot) Add(t_state.slot->runs, 1); // free30
}

/// A stage lookup, counted by the kind it ends as (Set), one in 16 timed (inclusive).
class LookupClock {
public:
    explicit LookupClock(Lookup kind_) {
        if (!Timed()) return; // free30
        slot = t_state.slot;
        if (!slot) return;
        kind = kind_;
        watch.Begin(); // FEAT-SGT-079 (ordered1)
        // The stage loops hold the lookups: a lookup is outermost when no other lookup holds it.
        nests = kind_ != LoopBuffers && kind_ != LoopTextures;
        if (nests) outer = t_state.look_depth++ == 0;
        if ((++t_state.look_seq[kind_ & 31] & 15) == 0) start = Ticks();
    }
    void Set(Lookup kind_) {
        kind = kind_;
    }
    ~LookupClock() {
        if (!slot) return;
        const std::uint64_t took = start != 0 ? Ticks() - start : 0;
        Add(slot->look[kind], 1);
        if (start != 0) {
            Add(slot->look_ticks[kind], took);
            Add(slot->look_sampled[kind], 1);
            Add(slot->clock_reads, 2);
        }
        // FEAT-SGT-079 (ordered1): did the lookup do ordered work (its own and what it called)?
        if (nests) --t_state.look_depth;
        if (const std::uint32_t bits = watch.Finish()) {
            OrderedCounts& o = slot->ord;
            const std::uint32_t hard = bits & kOrdHard;
            const std::uint32_t at = (hard == 0 ? 0 : (hard & ~kOrdRecorded) == 0 ? 1 : 2) * Lookups + kind;
            Add(o.look_wrote[at], 1);
            if (start != 0) {
                Add(o.look_wrote_ticks[at], took);
                Add(o.look_wrote_sampled[at], 1);
            }
            if (outer) {
                for (std::uint32_t b = bits; b != 0; b &= b - 1) Add(o.look_bit[std::countr_zero(b)], 1);
            }
        }
        Add(slot->ord.notes, 2);
    }
    LookupClock(const LookupClock&) = delete;
    LookupClock& operator=(const LookupClock&) = delete;

private:
    Slot* slot = nullptr;
    Lookup kind = Lookups;
    std::uint64_t start = 0;
    OrderedWatch watch{};
    bool nests = false, outer = false;
};

/// An outcome, counted only.
inline void NoteLookup(Lookup kind) {
    if (Timed() && t_state.slot) Add(t_state.slot->look[kind], 1); // free30
}

/// FEAT-SGT-079 (BUFMEMO): the memo-eligible shader-buffer lookups by address and key, with the
/// frame and the slot that last looked one up (any recorder; one slot a hash, a newer one takes
/// it). Counting only: made at the first use with the switch on.
struct alignas(16) SeenEntry {
    std::atomic<std::uint64_t> tag{0};
    std::atomic<std::uint64_t> at{0}; ///< frame << 8 | slot
};
inline constexpr std::size_t kSeen = std::size_t{1} << 16;
/// Notes the lookup; with `classify`, says when the same one was looked up before.
inline Lookup NoteSeen(std::uint64_t tag, std::uint64_t frame, bool classify) {
    static SeenEntry* const seen = new SeenEntry[kSeen];
    ThreadState& s = t_state;
    if (!s.slot) return RepeatNever;
    const std::uint64_t me = std::uint64_t(s.slot - g_slots.data());
    SeenEntry& e = seen[(tag * 0x9E3779B97F4A7C15ull) >> 48];
    Lookup kind = RepeatNever;
    if (classify && e.tag.load(std::memory_order_relaxed) == tag) {
        const std::uint64_t at = e.at.load(std::memory_order_relaxed);
        const std::uint64_t then = at >> 8;
        kind = then == frame       ? RepeatSameFrame
               : then + 1 == frame ? ((at & 0xff) == me ? RepeatLastSelf : RepeatLastOther)
                                   : RepeatOlder;
    }
    e.tag.store(tag, std::memory_order_relaxed);
    e.at.store(frame << 8 | me, std::memory_order_relaxed);
    return kind;
}

inline void NoteFrame() {
    if (Timed()) g_frames.fetch_add(1, std::memory_order_relaxed); // free30
}

} // namespace Native::LockTime
