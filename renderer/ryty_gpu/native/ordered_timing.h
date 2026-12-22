// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// DIAG-SGT-023 (SHADGT_DIAG_ORDERED_FRACTION=1): how much of the recorder's time per draw would
// have to run in draw order on a two-thread recorder (FEAT-SGT-022), and how much could run on
// both threads at once. A Scope at the top of a function attributes its time to that site.
// Time is exclusive: a scope's own time minus the scopes it encloses. Its kind is inherited:
// inside an ordered or barrier scope everything counts as ordered or barrier, whatever the
// child is. What remains of a draw's or dispatch's total once the tagged scopes are taken out
// is the parallel candidate. Off: one predictable branch per scope.
// Built only with diagnostics (SHADGT_DIAGNOSTICS: RelWithDebInfo and Debug by default); in
// Release, Enabled() is false at compile time, a Scope is empty and every count compiles away.

#include <array>
#include <cstdint>
#include <cstdlib>

#include "common/assert.h"
#include "common/diagnostics.h"

#if defined(_MSC_VER) || defined(__x86_64__) || defined(_M_X64)
#include <intrin.h>
#endif

#include "../../src/video_core/amdgpu/lock_time.h" // FEAT-SGT-079 (SHADGT_RECORDER_B_LOCKTIME)

namespace Native::OrderedTiming {

enum class Kind : std::uint8_t {
    Parallel,  ///< a draw or dispatch total: what tagged scopes leave is order-free
    Uncertain, ///< could become order-free with work (pipeline lookup, registry find, targets)
    Ordered,   ///< changes shared state or consumes pending state: needs the ticket turn
    Barrier,   ///< needs both recorder threads drained (splice, flip, fills, unmaps)
    /// The binding phase's own time (targets, buffers, textures, vertices, writebacks, image
    /// uploads; not the tagged sites inside it): ordered too if the recorders encode from a
    /// per-draw record resolved in draw order, order-free as the plan first had it.
    Resolve,
    /// From the end of the binding phase to the end of the draw or dispatch (render pass, state,
    /// descriptors, the draw itself, HUD and temporal re-records, the old coordinator's
    /// admission), less the tagged sites inside it: what an encode thread would take.
    Encode,
    Count,
};

enum Site : std::uint8_t {
    DrawTotal,
    DispatchTotal,
    Begin,
    Targets,
    MakeRegion,
    RefreshRegion,
    SortRegionWrites,
    MirrorBuffer,
    RefreshMirror,
    MakePendingMirrors,
    DropMirrors,
    PerFrameDrops,
    GatherOnGpu,
    SnapshotRange,
    Import,
    PrepareImages,
    WritebacksBefore,
    RegionPlan,
    GlobalBarrier,
    FlushWritebacks,
    RefreshSources,
    ApplyRewrite,
    RegistryFind,
    MakeImage,
    NoteWrites,
    CommitPrepared,
    LongSetsUpkeep,
    PipelineLookup,
    Splice,
    FindDisplay,
    FillCopyWrite,
    Mapping,
    BindPhase,
    EncodePhase,
    SiteCount,
};

inline constexpr std::array<Kind, SiteCount> kKind{
    Kind::Parallel,  Kind::Parallel,  Kind::Ordered,   Kind::Uncertain, Kind::Ordered,
    Kind::Ordered,   Kind::Ordered,   Kind::Uncertain, Kind::Ordered,   Kind::Ordered,
    Kind::Ordered,   Kind::Ordered,   Kind::Ordered,   Kind::Ordered,   Kind::Uncertain,
    Kind::Ordered,   Kind::Ordered,   Kind::Ordered,   Kind::Ordered,   Kind::Ordered,
    Kind::Ordered,   Kind::Ordered,   Kind::Uncertain, Kind::Ordered,   Kind::Ordered,
    Kind::Ordered,   Kind::Ordered,   Kind::Uncertain, Kind::Barrier,   Kind::Barrier,
    Kind::Barrier,   Kind::Barrier,   Kind::Resolve,   Kind::Encode,
};

inline constexpr std::array<const char*, SiteCount> kName{
    "draw",           "dispatch",       "Begin",           "ResolveTargets",
    "MakeRegion",     "RefreshRegion",  "SortRegionWrites", "MirrorBuffer",
    "RefreshMirror",  "MakePendingMirrors", "DropMirrors", "PerFrameDrops",
    "GatherOnGpu",    "SnapshotRange",  "Import",          "PrepareImages",
    "WritebacksBefore", "RegionPlan",   "GlobalBarrier",   "FlushWritebacks",
    "RefreshSources", "ApplyRewrite",   "RegistryFind",    "MakeImage",
    "NoteWrites",     "CommitPrepared", "LongSetsUpkeep",  "PipelineLookup",
    "Splice",         "FindDisplay",    "Fill/Copy/InlineWrite", "Unmap/NewMapping",
    "BindPhase",      "EncodePhase",
};

/// FEAT-SGT-079 (SHADGT_RECORDER_B_LOCKTIME=1): the coarse phase each site's time inside the
/// renderer's `mutex` goes to (lock_time.h); the draw and dispatch totals have none ("other").
inline constexpr std::array<std::uint8_t, SiteCount> kLockPhase = [] {
    namespace L = Native::LockTime;
    std::array<std::uint8_t, SiteCount> p{};
    p.fill(L::PhaseNone);
    for (const Site s : {MakeRegion, RefreshRegion, SortRegionWrites, MirrorBuffer, RefreshMirror,
                         MakePendingMirrors, DropMirrors, PerFrameDrops, GatherOnGpu, SnapshotRange,
                         Import, RegionPlan, Mapping}) {
        p[s] = L::PhaseMap;
    }
    for (const Site s : {Targets, PrepareImages, RefreshSources, ApplyRewrite, RegistryFind, MakeImage,
                         NoteWrites, FindDisplay}) {
        p[s] = L::PhasePicture;
    }
    p[PipelineLookup] = L::PhasePipeline;
    p[BindPhase] = L::PhaseBinding;
    p[CommitPrepared] = L::PhaseBindPrepared;
    for (const Site s : {EncodePhase, Begin, Splice, FillCopyWrite, LongSetsUpkeep}) {
        p[s] = L::PhaseEmit;
    }
    for (const Site s : {WritebacksBefore, FlushWritebacks, GlobalBarrier}) {
        p[s] = L::PhaseWriteback;
    }
    return p;
}();

/// FEAT-SGT-079 (free1): the read inventory's sites counted when entered at all: each reads or
/// writes state only the renderer's `mutex` protects before any per-job early test. Begin,
/// Targets, PerFrameDrops, PrepareImages, WritebacksBefore, ApplyRewrite, LongSetsUpkeep,
/// RefreshMirror and NoteWrites are counted by LockTime::NoteFreeRead marks past their early tests instead;
/// RegistryFind (shard locks) and PipelineLookup (the cache's shared lookup lock) are not
/// counted; the totals and phases hold no state. free2: SortRegionWrites (an atomic early test
/// past which the job is ordered), RefreshRegion (atomic tests; marked where it finds work),
/// MirrorBuffer (marked where the live index or the candidate books answer), SnapshotRange (the
/// context's own memo and upload chunks; leases and chunks under their own locks) and Import
/// (DirectMemory's own lock and lock-free coverage) are no longer counted on entry.
inline constexpr std::uint64_t kMutexOnlySites = [] {
    std::uint64_t m = 0;
    for (const Site s : {MakeRegion, MakePendingMirrors, DropMirrors, GatherOnGpu, RegionPlan, GlobalBarrier,
                         FlushWritebacks, RefreshSources, MakeImage, CommitPrepared, Splice,
                         FindDisplay, FillCopyWrite, Mapping}) {
        m |= std::uint64_t{1} << s;
    }
    return m;
}();
#ifdef SHADGT_DIAGNOSTICS
// PERF-SGT-367: checked by every scope (Common::DiagSwitch).
inline constinit Common::DiagSwitch g_enabled{[] {
    const char* env = std::getenv("SHADGT_DIAG_ORDERED_FRACTION");
    return env && env[0] == '1';
}};
inline bool Enabled() {
    return g_enabled.On();
}
#else
inline constexpr bool Enabled() {
    return false;
}
#endif

inline std::uint64_t Ticks() {
    return __rdtsc();
}

/// One thread's accumulated ticks, read and reset by that thread's report.
struct Totals {
    std::array<std::uint64_t, SiteCount> site{};
    std::array<std::uint64_t, SiteCount> calls{}; ///< entries of each site's scope
    std::array<std::uint64_t, static_cast<std::size_t>(Kind::Count)> kind{};
    std::uint64_t draws = 0;
    std::uint64_t dispatches = 0;
    /// Draws and dispatches whose binding phase ran to the end, and those of them that recorded
    /// resource work (copies, uploads, clears: a barrier) into the stream at their place.
    std::uint64_t resolved = 0;
    std::uint64_t resolve_recorded = 0;
    /// Runs of consecutive resolved draws and dispatches that recorded none, by length
    /// (1, 2-3, 4-7, ..., 128 and more): how many, and how many draws in them.
    std::array<std::uint64_t, 8> runs{};
    std::array<std::uint64_t, 8> run_draws{};
    std::uint64_t run = 0;
    /// FEAT-SGT-022: binder jobs, binds made on the recorder while it is on, drains, and the
    /// ticks the recorder waited for it (for a job slot, a bindings slot or a drain).
    std::array<std::uint64_t, 4> binder{};
    /// OPT-010 prepared draws, by outcome (see PreparedOutcome).
    std::array<std::uint64_t, 9> prepared{};
    /// Splices by the line that asked for them (the first 32 lines seen).
    std::array<std::pair<std::uint32_t, std::uint64_t>, 32> splice_lines{};
};

inline Totals& Local() {
    static thread_local Totals totals;
    return totals;
}

inline void EndRun(Totals& totals) {
    if (totals.run == 0) {
        return;
    }
    std::uint64_t bucket = 0;
    while (bucket < 7 && (totals.run >> (bucket + 1)) != 0) {
        ++bucket;
    }
    ++totals.runs[bucket];
    totals.run_draws[bucket] += totals.run;
    totals.run = 0;
}

/// A draw's or dispatch's binding phase ended; `recorded`: it recorded resource work.
/// What became of a direct draw's prepared bindings.
enum PreparedOutcome : std::uint8_t {
    PreparedFound,       ///< a prepared draw was taken for it
    PreparedMissing,     ///< none was there (or one made for another draw)
    PreparedRejected,    ///< CommitPrepared refused it: + the reason (pipeline, user data, unmap,
                         ///< images, buffers), 5 entries
    PreparedUsed = 7,    ///< bound from it
    PreparedDropped = 8, ///< bound from it, then dropped when the vertices changed its buffers
};

inline void NotePrepared(std::uint32_t outcome) {
    if (Enabled() && outcome < Local().prepared.size()) {
        ++Local().prepared[outcome];
    }
}

/// A splice that ended a list: both recorders drain, a run of draws resolved ahead ends.
enum BinderCount : std::uint8_t { BinderJobs, BinderInline, BinderDrains, BinderWaitTicks };

inline void NoteBinder(BinderCount what, std::uint64_t n = 1) {
    if (Enabled()) {
        Local().binder[what] += n;
    }
}

inline void NoteSplice(std::uint32_t line) {
    if (!Enabled()) {
        return;
    }
    EndRun(Local());
    for (auto& [at, count] : Local().splice_lines) {
        if (at == line || at == 0) {
            at = line;
            ++count;
            return;
        }
    }
}

inline void NoteResolve(bool recorded) {
    if (!Enabled()) {
        return;
    }
    Totals& totals = Local();
    ++totals.resolved;
    if (recorded) {
        ++totals.resolve_recorded;
        EndRun(totals);
    } else {
        ++totals.run;
    }
}

struct StackFrame {
    std::uint64_t start;
    std::uint64_t children;
    Site site;
    Kind kind; ///< effective: inherited from an ordered or barrier parent
};

struct Stack {
    std::array<StackFrame, 64> frames;
    std::uint32_t depth = 0;
};

inline Stack& LocalStack() {
    static thread_local Stack stack;
    return stack;
}

#ifdef SHADGT_DIAGNOSTICS
class Scope {
public:
    explicit Scope(Site site) {
        if (Native::LockTime::On()) { // FEAT-SGT-079 (SHADGT_RECORDER_B_LOCKTIME)
            if (Native::LockTime::Timed()) {
                Native::LockTime::PhaseEnter(kLockPhase[site]);
                phased = true;
            }
            Native::LockTime::NoteSite(site); // ordered1: the sites a job entered
        }
        if (Enabled()) [[unlikely]] {
            Begin(site);
        }
    }
    ~Scope() {
        if (phased) [[unlikely]] {
            Native::LockTime::PhaseLeave();
        }
        if (active) [[unlikely]] {
            End();
        }
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    // PERF-SGT-367: out of line, so that while the measure is off a scope is a load and a branch
    // where it is made. Its constructor had become too large to inline: a diagnostics build paid
    // a call for each scope (1.9 % of the recorder thread in a GT7 replay, with the measure off).
    SHAD_NO_INLINE void Begin(Site site) {
        Stack& stack = LocalStack();
        if (stack.depth >= stack.frames.size()) {
            return;
        }
        Kind kind = kKind[site];
        if (kind == Kind::Barrier && site != Splice) {
            EndRun(Local()); // both recorders drain here: a run of draws resolved ahead ends
        }
        if (stack.depth != 0) {
            const Kind parent = stack.frames[stack.depth - 1].kind;
            if (parent == Kind::Ordered || parent == Kind::Barrier) {
                kind = parent;
            }
        }
        stack.frames[stack.depth++] = {Ticks(), 0, site, kind};
        active = true;
    }
    SHAD_NO_INLINE void End() {
        Stack& stack = LocalStack();
        const StackFrame frame = stack.frames[--stack.depth];
        const std::uint64_t elapsed = Ticks() - frame.start;
        const std::uint64_t own = elapsed > frame.children ? elapsed - frame.children : 0;
        Totals& totals = Local();
        totals.site[frame.site] += own;
        ++totals.calls[frame.site];
        totals.kind[static_cast<std::size_t>(frame.kind)] += own;
        if (frame.site == DrawTotal) {
            ++totals.draws;
        } else if (frame.site == DispatchTotal) {
            ++totals.dispatches;
        }
        if (stack.depth != 0) {
            stack.frames[stack.depth - 1].children += elapsed;
        }
    }

    bool active = false;
    bool phased = false;
};
#else
// FEAT-SGT-079 (SHADGT_RECORDER_B_LOCKTIME=1): in Release a scope only marks the lock-time phase;
// off, one test of the switch (read once).
class Scope {
public:
    explicit Scope(Site site) noexcept {
        if (Native::LockTime::On()) {
            if (Native::LockTime::Timed()) {
                Native::LockTime::PhaseEnter(kLockPhase[site]);
                phased = true;
            }
            Native::LockTime::NoteSite(site); // ordered1: the sites a job entered
        }
    }
    ~Scope() {
        if (phased) {
            Native::LockTime::PhaseLeave();
        }
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    bool phased = false;
};
#endif

} // namespace Native::OrderedTiming
