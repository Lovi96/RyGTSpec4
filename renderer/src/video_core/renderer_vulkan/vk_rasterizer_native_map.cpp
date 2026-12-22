// FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1, counting only): the region map's books, counted for the
// region map design's first slice. Nothing kept here is read by anything but these counts; with
// the switch off no hook calls in here. At SHADGT_RECORDER_B_DOWNSTREAM=9 (S9) the page books
// kept here are the sequencer's own: it places and records region and mirror page copies from them.
#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"
#include "video_core/renderer_vulkan/vk_lost_book.h" // FEAT-SGT-079 (free15)
#include "core/guest_hash.h" // FEAT-SGT-079 (SHADGT_RECORDER_B_CHURN=1)
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <xxhash.h>

namespace Vulkan {

namespace {
using MapPipe = AmdGpu::DrawPipe;
// FEAT-SGT-079 (free52): 3, the most recorders built (MaxRecorders; SHADGT_RECORDER_COUNT=3). Each page
// stamp slot grows by one owner's job, index and flags (about 2 MB more over the 2^17 slots, made only
// with the map books on); the checks loop over the owners that run (MapReader::owners).
constexpr u32 MapOwnersMax = 3;     // owners the books are kept for
constexpr u64 MapReadCap = 256;     // pages one read looks at; the rest are counted as clipped
constexpr u64 MapStampCap = 4096;   // pages a cleared range stamps
constexpr size_t MapLogSize = 1024; // structure changes kept for the read checks
constexpr u32 MapSlotBits = 17;     // page stamps, by hash (a newer page in a slot replaces it)
constexpr size_t MapDistinctCap = size_t{1} << 16;

thread_local u8 t_map_use = 0;
thread_local u8 t_map_pic = 0;
thread_local u8 t_map_route = 0;

/// The deal's owner of a job: a second owner's draw is the second's, everything else the first's.
u8 MapDealOwner(u64 job) {
    return u8(MapPipe::JobOwnerOf(job)); // FEAT-SGT-079 (free52): by index (two owners: as before)
}

/// A recorder thread's job, when it could start before other owners' jobs: for each other owner,
/// its jobs queued before this one (`before`), the first of them after this job's anchor
/// (`upper`: those from there on could still be unrecorded if it ran ahead), and the first not
/// recorded when this job's run started (`low`, sampled before the turn wait as the ahead line's
/// "not done yet" is; never below `upper`).
struct MapReader {
    u64 job = 0;
    bool ahead = false, sampled = false;
    u8 me = 0;
    u8 owners = 2; ///< free52: the owners that run (at most MapOwnersMax)
    std::array<u64, MapOwnersMax> before{}, upper{}, low{};
};
thread_local MapReader t_map_reader;

struct MapWriter {
    u64 job = 0, idx = 0; ///< idx: the owner's jobs queued before this one
    u8 owner = 0xff;      ///< 0xff: no job (another thread, or work outside a job)
};

/// 0: not a conflict; 1: the writer is another owner's job after the reader's anchor (upper
/// bound); 2: and it was not recorded when the reader's run started.
u32 MapConflict(const MapReader& r, u8 owner, u64 job, u64 idx) {
    if (owner >= MapOwnersMax || owner == r.me || job == 0 || job >= r.job ||
        r.job - job >= MapPipe::JobBooksWindow() / 2) {
        return 0; // its own owner's, no job, or old enough to be done
    }
    if (idx < r.upper[owner] || idx >= r.before[owner]) {
        return 0;
    }
    return idx >= r.low[owner] ? 2 : 1;
}

u64 MapNs(std::chrono::steady_clock::time_point from) {
    return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now() - from)
                   .count());
}

template <typename Map>
void MapEraseIn(Map& map, VAddr begin, VAddr end) {
    map.erase(map.lower_bound(begin), map.lower_bound(end));
}

// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=10, S10): one change of the region map, stamped
// with the job that made it (0: no job: the mapping thread, work outside a job): the extents it
// took out, then those it put in. Immutable once published.
struct S10Intent {
    u64 seq = 0, job = 0;
    bool in_ring = false; ///< met as a marker in its owner's ring (else queued, met by seq)
    std::vector<std::pair<VAddr, VAddr>> removed, added;
    /// FEAT-SGT-079 (S11): the Region of each added extent (carried, never dereferenced here).
    bool s11 = false;
    std::vector<void*> added_ptrs;
    u64 taken_in = 0; ///< FEAT-SGT-079 (S14): regions_taken_in's rise this intent stands for
};
using S10Map = std::map<VAddr, VAddr>; ///< region extents by begin
/// Takes an extent out: exactly (true), or whatever overlaps it (false: the map had other extents).
bool S10Remove(S10Map& map, VAddr begin, VAddr end) {
    if (const auto it = map.find(begin); it != map.end() && it->second == end) {
        map.erase(it);
        return true;
    }
    auto it = map.upper_bound(begin);
    if (it != map.begin() && std::prev(it)->second > begin) --it;
    while (it != map.end() && it->first < end) it = map.erase(it);
    return false;
}
/// Puts an extent in (false: something overlapped it, taken out first).
bool S10Add(S10Map& map, VAddr begin, VAddr end) {
    auto it = map.upper_bound(begin);
    if (it != map.begin() && std::prev(it)->second > begin) --it;
    bool clean = true;
    while (it != map.end() && it->first < end) {
        it = map.erase(it);
        clean = false;
    }
    map.emplace(begin, end);
    return clean;
}
/// The extents over [begin, end) (sorted).
std::vector<std::pair<VAddr, VAddr>> S10Over(const S10Map& map, VAddr begin, VAddr end) {
    std::vector<std::pair<VAddr, VAddr>> out;
    auto it = map.upper_bound(begin);
    if (it != map.begin() && std::prev(it)->second > begin) --it;
    for (; it != map.end() && it->first < end; ++it) out.emplace_back(it->first, it->second);
    return out;
}
/// A recorder thread's view (snapshot + every intent in the log), kept while nothing changed and
/// its job is not below an intent's.
struct S10View {
    u64 version = ~u64{0}, max_job = 0;
    S10Map map;
};
thread_local S10View t_s10_view;
/// Intents published on this thread, handed to the sequencer once the index lock is released.
thread_local std::vector<std::shared_ptr<S10Intent>> t_s10_pending;
/// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=11, S11): a recorder thread's view as RegionOver
/// reads it: flat sorted extents with their Region, rebuilt when the version changes or a lookup
/// comes from a job below one in the log. A null Region: an extent a left-out (higher job's)
/// intent took out, answered from the live index instead. Counts kept here, added to the books
/// every 64 lookups and at each rebuild (no shared atomic per lookup).
using S11Ptrs = std::map<VAddr, void*>;
struct S11View {
    u64 version = ~u64{0}, job = 0, max_job = 0;
    bool filtered = false, off = false;
    bool keeps = false; ///< FEAT-SGT-079 (S12): filtered, and may answer with a kept region
    u64 taken_in = 0; ///< FEAT-SGT-079 (S14): regions_taken_in as this view counts it
    /// FEAT-SGT-079 (S14): extents left-out (higher jobs') intents put in (filtered views only).
    std::vector<std::pair<VAddr, VAddr>> unseen_added;
    u64 missed = 0; ///< reads answered "none" over one of those
    u64 taken_reads = 0; ///< take-in counts read from it
    std::vector<VAddr> begins, ends;
    std::vector<void*> ptrs;
    u64 lookups = 0, outside = 0, stale = 0, filtered_lookups = 0, checks = 0, differs = 0, off_lookups = 0;
};
thread_local S11View t_s11_view;
/// SHADGT_RECORDER_B_VIEW_CHECK=1 (with S11): every view lookup is checked against the live
/// index, not one in 64.
bool S11FullCheck() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_VIEW_CHECK");
        return env && env[0] == '1';
    }();
    return on;
}
constexpr u64 S11Sample = 64;
/// FEAT-SGT-079 (S13): per reader kind (walk, at): reads from the view, outside a job,
/// view off, no usable region, checked, differing. Kept here, added to the books every 64.
enum S13Count : u8 { S13Moved, S13Outside, S13Off, S13Stale, S13Checks, S13Differs, S13Counts };
struct S13Thread {
    std::array<std::array<u64, S13Counts>, 2> n{};
    std::array<u64, 2> events{}; ///< never reset: one read in 64 of each kind is checked
};
thread_local S13Thread t_s13;
/// FEAT-SGT-079 (S12): this thread's last intent that took regions out (seq, job), which the
/// regions it took out are tied to (S12Retire).
struct S12Last {
    u64 seq = 0, job = 0;
};
thread_local S12Last t_s12_last;
// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=16, S16): one change of the mirror index, stamped
// with the job that made it (0: no job), compared by (begin, end, Mirror): the entries it took
// out, then those it put in. Immutable once published.
using V1Entry = std::tuple<VAddr, VAddr, void*>;
struct V1Intent {
    u64 seq = 0, job = 0;
    bool in_ring = false;
    std::vector<V1Entry> removed, added;
    /// FEAT-SGT-079 (free24): the live index after this intent (what the publisher's v1_known became), and
    /// its place in the publish order (seq may be keyed by job: MapJobKeys).
    std::shared_ptr<const std::vector<V1Entry>> full;
    u64 arrival = 0;
};
using V1Map = std::map<VAddr, std::pair<VAddr, void*>>; ///< begin -> (end, Mirror)
/// A recorder thread's mirror view (flat, as the live index), rebuilt when the version moves or
/// its job is below one in the log. Counts kept here, added to the books every 64 lookups.
struct V1View {
    u64 version = ~u64{0}, job = 0, max_job = 0;
    bool filtered = false, off = false;
    std::vector<VAddr> begins, ends;
    std::vector<void*> ptrs;
    u64 lookups = 0, outside = 0, stale = 0, checks = 0, differs = 0, off_lookups = 0;
};
thread_local V1View t_v1_view;
thread_local std::vector<std::shared_ptr<V1Intent>> t_v1_pending;
// FEAT-SGT-079 (free3, SHADGT_RECORDER_B_VALIDATE=1): a region or mirror answer a recorder's job
// took (RegionOver, MirrorHolding), as the sequencer checks it: the range, the answer (a pointer,
// compared only, never dereferenced), its number in the change order and its kind.
struct ValAnswer {
    VAddr address = 0;
    u64 size = 0;
    const void* answer = nullptr;
    u64 seq = 0;
    u8 kind = 0; ///< 0 region, 1 mirror
};
/// Records go down the ring in fixed batches (no allocation per answer).
struct ValBatch {
    static constexpr u32 Size = 4;
    std::array<ValAnswer, Size> a{};
    u32 n = 0;
    u64 job = 0;
};
/// A thread's answers not handed over yet, with the job, ring and list they belong to.
struct ValPending {
    std::vector<ValAnswer> list;
    u64 job = 0, serial = 0;
    const void* ring = nullptr;
};
thread_local ValPending t_val;
/// FEAT-SGT-079 (S16, views2): the generations' book. A bump in a job is logged with its job and
/// amount; a job's value is the live counter less the logged bumps of jobs after its own (read
/// under the book's lock, which every bump takes with the live counter's add, so the two agree).
/// A bump with no job is not logged: every job sees it. The sequencer drops a logged bump once
/// every job below its own is recorded (no reader can leave it out then).
/// which: 0 buffer_generation, 1 buffer_hard_generation, 2 the registry's generation,
/// 3 samplers_dropped.
inline constexpr u32 V1GenKinds = 4;
struct V1GenEntry {
    u64 job = 0, n = 0;
    u8 which = 0;
    u64 from = 0; ///< the count before it
};
struct V1GenBook {
    std::mutex m; ///< leaf
    std::map<u64, V1GenEntry> log; ///< seq ->
    u64 next_seq = 0;
    std::atomic<u64> version{0}, logged{0};
    std::array<std::atomic<u64>, V1GenKinds> bumps_job{}, bumps_free{}, reads{}, checks{};
    std::atomic<u64> folded{}, fold_unsure{}, outside{}, differs{}, off_reads{}, rebuilds{}, filtered{};
    std::atomic<u64> ns{}, seq_ns{}, log_over{}, fast{}, kept{};
    std::atomic<u64> max_job{0}; ///< stamps1: the highest job in the log (0: none), under m to write
    /// How far live is ahead of job's value, under m; left: some is.
    u64 Ahead(u8 which, u64 job, bool* left = nullptr) const {
        u64 ahead = 0;
        for (const auto& [seq, e] : log) {
            if (e.which == which && e.job > job) ahead += e.n;
        }
        if (left && ahead != 0) *left = true;
        return ahead;
    }
};
V1GenBook g_v1_gen;
struct V1GenThread {
    std::array<u64, V1GenKinds> version{~u64{0}, ~u64{0}, ~u64{0}, ~u64{0}}, job{}, value{};
    std::array<u64, V1GenKinds> ahead{}; ///< FEAT-SGT-079 (free14): the later jobs' bumps left out of value
    std::array<bool, V1GenKinds> filtered{};
    bool off = false;
    std::array<u64, V1GenKinds> reads{}, checks{};
    u64 outside = 0, differs = 0, off_reads = 0, fast = 0, kept = 0;
};
thread_local V1GenThread t_v1_gen;
void V1GenFlush(V1GenThread& t) {
    V1GenBook& g = g_v1_gen;
    const auto add = [](std::atomic<u64>& c, u64& n) {
        if (n) c.fetch_add(std::exchange(n, 0), std::memory_order_relaxed);
    };
    for (u32 k = 0; k < V1GenKinds; ++k) add(g.reads[k], t.reads[k]), add(g.checks[k], t.checks[k]);
    add(g.outside, t.outside), add(g.differs, t.differs), add(g.off_reads, t.off_reads);
    add(g.fast, t.fast), add(g.kept, t.kept);
}
// FEAT-SGT-079 (free14): a buffer generation (which 0 and 1) read as of a job that leaves later
// jobs' bumps out is shown with how many it leaves out in the top bits. The memos store and
// compare what is shown: a value read with nothing left out (outside a job, the live counter, or a
// job with no later bump) and one read as of a job leaving bumps out were the same number when
// they told different things. A memo made from the live map (live L, a later job's region change
// in it) then answered a lower job after a bump that job must see (as of it: L + 1 - 1 = L) with
// a buffer released since. The memos only compare for equality (the sums of generations too).
u64 V1GenShown(u64 value, u64 ahead, u8 which) {
    if (ahead == 0 || which > 1) return value;
    return value + (std::min<u64>(ahead, 0xffff) << 48);
}
} // namespace

/// One change of the page books for the sequencer's shadow: met by the sequencer where a
/// recorder's ring has it (a marker), or taken from the queue before the next marker numbered
/// after it.
struct NativeRenderer::MapEvent {
    /// Use: FEAT-SGT-079 (S9); Structure: FEAT-SGT-079 (S10)
    enum Kind : u8 { Set, Clear, Range, Downloads, Take, Use, Structure };
    u64 seq = 0;
    u8 kind = 0, book = 0;
    VAddr a = 0, b = 0;
    std::vector<VAddr> pages;
    std::vector<std::array<VAddr, 3>> marks; ///< page, from, to
    std::unique_ptr<MapTakeNote> take;
    std::shared_ptr<const S10Intent> intent; ///< FEAT-SGT-079 (S10)
    std::shared_ptr<const V1Intent> mirror; ///< FEAT-SGT-079 (S16)
};

struct NativeRenderer::MapBooks {
    using Counter = std::atomic<u64>;
    using Tri = std::array<Counter, 3>;
    static void Add(Counter& c, u64 n = 1) {
        c.fetch_add(n, std::memory_order_relaxed);
    }
    static u64 Take(Counter& c) {
        return c.exchange(0, std::memory_order_relaxed);
    }

    // 1. Changes and page marks by the thread that made them: 0 a recorder in a job, 1 a recorder
    // outside one (idle hook, urgent work, leave and end items), 2 another thread.
    std::array<Tri, MapChanges> changes{};
    std::array<std::array<Tri, 2>, MapPageBooks> marks{}; ///< pages [book][cleared, set][thread]
    std::array<Counter, MapPageBooks> range_clears{};     ///< ranges cleared whole (drops, unmaps)
    // 2. Page works [region, mirror].
    std::array<Counter, 2> works{}, work_pages{}, work_bytes{}, work_ns{}, work_ended{};
    // 5. Lists.
    Counter lists{}, lists_runs{}, lists_spans{}, lists_owner{}, lists_no_job{}, item_stamps{};
    // 6. Map reads in picture work [pic][route], and those works.
    std::array<Tri, 3> pic_reads{};
    std::array<Counter, 3> pic_works{};
    // 3. Reads by jobs that could start ahead.
    std::array<Counter, MapOwnersMax> jobs_checked{}, reads_checked{};
    Counter jobs_unsampled{}, reads_clipped{}, owners_over{}, distinct_over{};
    /// [upper, sampled][book][value, shape, books][none, copy, not repairable, no repair asked]
    std::array<std::array<std::array<std::array<Counter, 4>, 3>, MapBooksAll>, 2> reads{};
    std::array<std::array<Counter, MapBooksAll>, 2> converse{}; ///< [def][book]
    std::mutex distinct_mutex; ///< leaf
    std::array<std::unordered_set<u64>, 2> read_keys, write_keys; ///< book << 56 ^ entry

    struct Slot {
        std::atomic<u64> key{0};
        std::array<std::atomic<u64>, MapOwnersMax> job{}, idx{};
        std::array<std::atomic<u8>, MapOwnersMax> flags{}; ///< 1 changed; 2, 4 read ahead (def)
        std::atomic<u8> last{0xff};
    };
    std::unique_ptr<Slot[]> slots{new Slot[size_t{1} << MapSlotBits]};
    std::array<std::array<Counter, MapOwnersMax>, MapPageBooks> page_last{}; ///< newest idx + 1

    struct LogEntry {
        u64 seq = 0, job = 0, idx = 0;
        VAddr begin = 0, end = 0;
        u8 change = 0, owner = 0xff, counted = 0;
    };
    std::mutex log_mutex; ///< leaf
    std::array<LogEntry, MapLogSize> log{};
    u64 log_count = 0;
    std::array<Counter, MapOwnersMax> log_last{}; ///< newest idx + 1

    // 4. The sequencer's shadow.
    Counter seq{0};
    std::mutex queue_mutex; ///< leaf
    std::multimap<u64, std::shared_ptr<MapEvent>> queued; // FEAT-SGT-079 (free11): job keys may repeat
    Counter events_marked{}, events_queued{}, queued_applied{}, queue_dropped{};
    /// Sequencer only: the page books by page (dirty: the first and the last seq that filed
    /// it since it was taken).
    std::map<VAddr, std::pair<u64, u64>> rdirty, mdirty;
    std::map<VAddr, u64> cpu;
    std::set<VAddr> gpu;
    std::map<VAddr, std::vector<std::array<u64, 3>>> dl; ///< page: (seq, from, to)
    u64 last_seq = 0;
    Counter went_back{}, takes_no_ring{}, kind_pages{}, kind_differs{}, model_differs{}, shadow_ns{};
    std::array<Counter, 2> takes{}, take_pages{}, set_differs{}, would_skip{}, would_add{}, slot_skips{};
    bool logged = false;

    // FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=9, S9): page tickets [region, mirror]. Written by
    // recorders (tickets, pages, bytes, recorder ns, left on the recorder); placed by the
    // sequencer: slots run, pages and bytes copied, pages skipped (its book: not due), slots that
    // copied nothing, pages its book had due in the range but not in the ticket, pages copied
    // again with no filing between (must be 0), users that found nothing to copy, and of them
    // those whose range the book had a page due in before them (must be 0).
    std::array<Counter, 2> s9_tickets{}, s9_ticket_pages{}, s9_ticket_bytes{}, s9_recorder_ns{}, s9_left{};
    std::array<Counter, 2> s9_slots{}, s9_pages{}, s9_bytes{}, s9_skipped{}, s9_empty{}, s9_missing{};
    std::array<Counter, 2> s9_twice{}, s9_uses{}, s9_use_early{};
    /// FEAT-SGT-079 (free10): of the skipped pages, those copied all the same (LostCopiesKept).
    std::array<Counter, 2> s9_kept{};
    /// free10: a ticket's pages the book has not due are copied anyway while draws may run out of
    /// turn (FREE=2 or 3; at level 1 a skip does not occur). SHADGT_RECORDER_B_FREE_S9_SKIP=1
    /// (test): skipped as in free9.
    static bool LostCopiesKept() {
        static const bool kept = [] {
            const char* env = std::getenv("SHADGT_RECORDER_B_FREE_S9_SKIP");
            return Native::LockTime::FreeConfigured() >= 2 && !(env && env[0] == '1');
        }();
        return kept;
    }
    /// Region pages: copy kind against the recorder's old choice and the model against the live
    /// books (both must be 0 in turn), the recorder's choice used where the ticket cannot carry
    /// the sequencer's (must be 0), runs the sequencer found itself, pages whose downloads it
    /// copied; sequencer time placing.
    Counter s9_kind_pages{}, s9_kind_differs{}, s9_model_differs{}, s9_fallback{}, s9_runs_here{};
    Counter s9_download_pages{}, s9_ns{};
    /// Sequencer only: pages it copied that were not filed again since [region, mirror].
    std::array<std::set<VAddr>, 2> placed;

    // FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=10, S10): region map intents.
    // Publishers (buffer_map_mutex held exclusively): the live index at the last intent, and the
    // job of the intent that put each extent in.
    std::vector<std::pair<VAddr, VAddr>> s10_known;
    std::map<VAddr, u64> s10_made_by;
    // Under s10_mutex (leaf): the intents published and not yet applied, by seq; the sequencer's
    // map as of what it applied; the version (changes at each publish and apply).
    std::mutex s10_mutex;
    std::map<u64, std::shared_ptr<const S10Intent>> s10_log;
    std::shared_ptr<const S10Map> s10_snapshot = std::make_shared<const S10Map>();
    std::atomic<u64> s10_version{0};
    // Sequencer only: its map, the highest job applied, intents held for an extent not yet made.
    S10Map s10_map;
    u64 s10_max_job = 0;
    std::vector<std::shared_ptr<const S10Intent>> s10_held;
    Counter s10_held_now{}; ///< s10_held's size, for the report
    // Counts: published [in a job, no job], extents taken out / put in; applied, held, applied
    // out of job order (must be 0), not matching the sequencer's map (must be 0), fallback taken
    // (a change of an extent a higher job made), reads compared / differing (must be 0), whole
    // map compares / differing (must be 0), log over its cap, recorder and sequencer ns.
    std::array<Counter, 2> s10_published{};
    Counter s10_removed{}, s10_added{}, s10_applied{}, s10_held_count{}, s10_out_of_order{};
    Counter s10_mismatch{}, s10_fallback{}, s10_reads{}, s10_read_differs{}, s10_wholes{};
    Counter s10_whole_differs{}, s10_log_over{}, s10_recorder_ns{}, s10_ns{}, s10_filtered{};
    // FEAT-SGT-079 (S11): the Region of each extent in s10_map (sequencer only) and its snapshot
    // (under s10_mutex, published with s10_snapshot). Counts: view lookups, lookups outside a job
    // (live index), answered live for an extent a left-out intent took out (must be 0 in turn),
    // lookups on a view that left out a higher job's intent (must be 0 in turn), sampled checks
    // against the live index and differing (must be 0), views rebuilt, compared whole (extents
    // and Regions) / differing (must be 0), left out a higher job's intent (must be 0 in turn),
    // extents with no Region (must be 0); ns rebuilding views.
    S11Ptrs s11_ptrs;
    std::shared_ptr<const S11Ptrs> s11_ptr_snapshot = std::make_shared<const S11Ptrs>();
    Counter s11_lookups{}, s11_outside{}, s11_stale{}, s11_filtered_lookups{}, s11_checks{};
    Counter s11_differs{}, s11_builds{}, s11_wholes{}, s11_whole_differs{}, s11_filtered{};
    Counter s11_no_ptr{}, s11_ns{}, s11_off_lookups{};
    // FEAT-SGT-079 (S14): the take-in count: the publishers' last regions_taken_in (under
    // buffer_map_mutex held exclusively), the applied total (sequencer) and its snapshot (under
    // s10_mutex). Counts: reads answered "none" over a region a left-out intent put in (0 in
    // turn), take-in counts read from a view / differing from regions_taken_in on an unfiltered
    // view (must be 0); makes and drops (and per-frame scans) planned from the view / differing
    // from the live plan (must be 0); CPU-written pages filed into kept regions, writes over no
    // region (live or kept); ns planning and filing.
    u64 s14_last_taken = 0, s14_applied = 0, s14_taken_snapshot = 0;
    std::atomic<bool> s14_started{false}; ///< an intent carried a take-in count (S14)
    Counter s14_missed{}, s14_taken_reads{}, s14_taken_differs{}, s14_taken_checks{};
    std::array<Counter, 3> s14_plans{}, s14_plan_differs{};
    std::array<Counter, 4> s14_skips{}; ///< outside a job, view off, filtered, not sampled
    Counter s14_kept_pages{}, s14_no_region{}, s14_ns{}, s14_file_ns{};
    // FEAT-SGT-079 (S15): per writer kind (NativeRenderer::S15Kind) and count (S15Count).
    std::array<std::array<Counter, NativeRenderer::S15Counts>, NativeRenderer::S15Kinds> s15{};
    Counter s15_filtered_writes{}; ///< FEAT-SGT-079 (free12): filtered makes for a write
    Counter s15_plans_refused{}, s15_ns{};
    std::atomic<u64> s12_kept_count{}; ///< s12_kept's size, read with no lock (S14)
    // FEAT-SGT-079 (S12): regions taken out, kept whole by the intent (seq) that took them out
    // until the sequencer applied it and every job below its job is recorded (under s12_mutex,
    // a leaf); the Regions kept (a view of a lower job may hold one).
    struct S12Kept {
        std::vector<NativeRenderer::RegionNode> nodes;
        u64 job = 0, bytes = 0;
        /// FEAT-SGT-079 (free7): with draws free, the highest job taken after the unlink: every
        /// job up to it is recorded before the regions go (a higher job's free draw may still
        /// read one through a memo); 0: not asked.
        u64 stamp = 0;
        u64 flight = 0; ///< free9: DrawPipe::FlightMark() at the (last) unlink
        bool applied = false;
        std::chrono::steady_clock::time_point at;
    };
    u64 s12_free_keys = 0; ///< FEAT-SGT-079 (free7): keys of regions kept with no intent (under s12_mutex)
    Counter s12_free_kept{}, s12_free_waits{}, s12_free_late{}; ///< free7: kept with no intent, sweeps that waited for the stamp, freed by the 1 s limit
    std::mutex s12_mutex;
    std::map<u64, S12Kept> s12_kept;
    std::unordered_set<const void*> s12_alive;
    u64 s12_bytes_now = 0, s12_bytes_peak = 0; ///< under s12_mutex
    // Counts: taken out [merge or grow, drop] and bytes; freed as before (no intent to tie them
    // to); freed by the sequencer, and at their applying a lower job not yet recorded (kept: must
    // be 0 in turn), the job books not able to say (freed on the apply alone); longest kept (jobs,
    // us); views that kept a taken-out region (a lower job's), that met one already freed (must be
    // 0); recorder and sequencer ns.
    std::array<Counter, 2> s12_retired{};
    Counter s12_retired_bytes{}, s12_no_intent{}, s12_freed{}, s12_freed_bytes{}, s12_unrecorded{};
    Counter s12_no_witness{}, s12_view_kept{}, s12_view_freed{}, s12_recorder_ns{}, s12_ns{};
    Counter s12_view_live{}; ///< FEAT-SGT-079 (free11): of free9's "freed", those the live map still holds
    std::atomic<u64> s12_longest_jobs{}, s12_longest_us{};
    std::atomic<u64> s12_max_job{}; ///< s10_max_job, for the 10 s line's sweep
    /// 0: every job below `job` is recorded; 1: one is not; 2: the job books cannot say.
    u32 S12Lower(u64 job) const {
        if (job == 0) {
            return 0;
        }
        const u64 max_job = s12_max_job.load(std::memory_order_relaxed);
        if (max_job > job && max_job - job >= MapPipe::JobBooksWindow() / 2) {
            return 0; // old enough to be done (as MapConflict)
        }
        u64 sum = 0;
        bool all = true;
        for (u32 o = 0; o < MapPipe::OwnerCount(); ++o) {
            const u64 before = MapPipe::OwnerJobsBefore(o, job);
            sum += before;
            all &= MapPipe::OwnerJobsDone(o) >= before;
        }
        return sum != job - 1 ? 2 : all ? 0 : 1;
    }
    static void Max(std::atomic<u64>& c, u64 v) {
        for (u64 old = c.load(std::memory_order_relaxed);
             v > old && !c.compare_exchange_weak(old, v, std::memory_order_relaxed);) {
        }
    }
    /// Sequencer: the intent `seq` that took regions out is applied; free what may go.
    void S12Applied(u64 seq) {
        {
            std::scoped_lock lock{s12_mutex};
            const auto it = s12_kept.find(seq);
            if (it == s12_kept.end()) {
                return;
            }
            it->second.applied = true;
            if (S12Lower(it->second.job) == 1) Add(s12_unrecorded); // kept: checked again later
        }
        S12Sweep();
    }
    /// Frees the kept regions whose intent is applied and whose lower jobs are all recorded (on
    /// the sequencer; the 10 s line also asks). Destroyed with the lock released.
    void S12Sweep() {
        const auto from = std::chrono::steady_clock::now();
        std::vector<S12Kept> going;
        {
            std::scoped_lock lock{s12_mutex};
            for (auto it = s12_kept.begin(); it != s12_kept.end();) {
                const u32 lower = it->second.applied ? S12Lower(it->second.job) : 1;
                if (lower == 1) {
                    ++it;
                    continue;
                }
                // FEAT-SGT-079 (free7): and every job up to the stamp recorded (books unable to
                // say: waited up to 1 s, then freed, counted).
                if (const u64 stamp = it->second.stamp; stamp != 0) {
                    // (as KEEPS's KeepLower: no job past the stamp taken yet, its books may be unwritten)
                    const u32 up_to = MapPipe::JobsTaken() <= stamp ? 2u : S12Lower(stamp + 1);
                    if (up_to == 1 || (up_to == 2 && from - it->second.at < std::chrono::seconds{1})) {
                        Add(s12_free_waits);
                        ++it;
                        continue;
                    }
                    if (up_to == 2) Add(s12_free_late);
                }
                // FEAT-SGT-079 (free9): and no job begun before the unlink still runs.
                if (!MapPipe::FlightClear(it->second.flight)) {
                    Add(s12_free_waits);
                    ++it;
                    continue;
                }
                if (lower == 2) Add(s12_no_witness);
                for (auto& node : it->second.nodes) s12_alive.erase(&node.mapped());
                s12_bytes_now -= it->second.bytes;
                Add(s12_freed, it->second.nodes.size());
                Add(s12_freed_bytes, it->second.bytes);
                const u64 max_job = s12_max_job.load(std::memory_order_relaxed);
                if (it->second.job != 0) { // job 0 (no job): no stamp to count from
                    Max(s12_longest_jobs, max_job > it->second.job ? max_job - it->second.job : 0);
                }
                Max(s12_longest_us, u64(std::chrono::duration_cast<std::chrono::microseconds>(
                                            from - it->second.at).count()));
                going.push_back(std::move(it->second));
                it = s12_kept.erase(it);
            }
            s12_kept_count.store(s12_kept.size(), std::memory_order_relaxed); // FEAT-SGT-079 (S14)
        }
        going.clear(); // the regions and their buffers (the device frees those once run)
        Add(s12_ns, MapNs(from));
    }
    std::atomic<bool> s11_started{false}; ///< an intent was published at S11
    std::atomic<bool> s11_poisoned{false}; ///< an intent went past the log's cap: views stay off
    std::array<std::array<Counter, S13Counts>, 2> s13{}; ///< FEAT-SGT-079 (S13)
    void S13Flush(S13Thread& t) {
        for (size_t k = 0; k < t.n.size(); ++k) {
            for (size_t c = 0; c < S13Counts; ++c) {
                if (t.n[k][c]) Add(s13[k][c], std::exchange(t.n[k][c], 0));
            }
        }
    }
    void S11Flush(S11View& v) {
        if (v.lookups) Add(s11_lookups, std::exchange(v.lookups, 0));
        if (v.outside) Add(s11_outside, std::exchange(v.outside, 0));
        if (v.stale) Add(s11_stale, std::exchange(v.stale, 0));
        if (v.filtered_lookups) Add(s11_filtered_lookups, std::exchange(v.filtered_lookups, 0));
        if (v.checks) Add(s11_checks, std::exchange(v.checks, 0));
        if (v.differs) Add(s11_differs, std::exchange(v.differs, 0));
        if (v.off_lookups) Add(s11_off_lookups, std::exchange(v.off_lookups, 0));
        if (v.missed) Add(s14_missed, std::exchange(v.missed, 0)); // FEAT-SGT-079 (S14)
    }

    // FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=16, S16): mirror index intents. Publishers
    // (buffer_map_mutex held exclusively): the live index at the last intent. Under v1_mutex
    // (leaf): the intents published and not yet applied, by seq; the sequencer's index as of what
    // it applied; the version (moves at each publish and apply). Sequencer only: its index and
    // the highest job applied.
    std::vector<V1Entry> v1_known;
    std::mutex v1_mutex;
    std::map<u64, std::shared_ptr<const V1Intent>> v1_log;
    std::shared_ptr<const V1Map> v1_snapshot = std::make_shared<const V1Map>();
    std::atomic<u64> v1_version{0};
    V1Map v1_map;
    u64 v1_max_job = 0;
    /// FEAT-SGT-079 (free24): intents are diffs against the live index in publish order, applied in seq
    /// order, which MapJobKeys makes job order; two recorders' changes of one entry published in the other
    /// order do not match there (counted), and the sequencer's index then stayed apart from the live one
    /// for good, every whole view compare differing and the views off. Sequencer only: the live index after
    /// the last intent published that it applied (by arrival, counted under the map lock held
    /// exclusively); when the log empties every published intent is applied, and the index is set from it.
    u64 v1_arrivals = 0; ///< publishers (buffer_map_mutex held exclusively)
    u64 v1_full_seq = 0; ///< (the arrival)
    std::shared_ptr<const std::vector<V1Entry>> v1_full;
    Counter v1_resyncs{}, v1_resync_differs{};
    std::atomic<bool> v1_poisoned{false}; ///< an intent past the log's cap: views stay off
    std::array<Counter, 2> v1_published{};
    Counter v1_removed{}, v1_added{}, v1_applied{}, v1_out_of_order{}, v1_mismatch{}, v1_log_over{};
    Counter v1_lookups{}, v1_outside{}, v1_stale{}, v1_checks{}, v1_differs{}, v1_off_lookups{};
    Counter v1_builds{}, v1_wholes{}, v1_whole_differs{}, v1_filtered{}, v1_recorder_ns{}, v1_ns{};
    Counter v1_emitted[2]{}; ///< [in an owner's ring, queued]
    // FEAT-SGT-079 (free3, SHADGT_RECORDER_B_VALIDATE=1): the answer records. Recorder side: noted
    // [kind], not noted (outside a job; no owner's ring; the view kind off; an own change not yet
    // handed over [kind]), dropped (job or list changed before the hand-over), markers, ring bytes,
    // recorder ns. Sequencer side [kind]: checked, would differ, not checkable (region intents held),
    // and its ns.
    std::array<Counter, 2> val_noted{}, val_no_book{}, val_own_pending{}, val_checked{}, val_differs{};
    Counter val_outside{}, val_no_ring{}, val_dropped{}, val_markers{}, val_ring_bytes{}, val_recorder_ns{};
    Counter val_repeats{}; ///< FEAT-SGT-079 (free4): an answer already pending in the same job, not recorded again
    Counter val_held{}, val_seq_ns{};
    /// Sequencer: a batch met in replay order. Each answer is compared with what the books it
    /// applied answer for the same range (changes queued with a lower number applied first, as Run).
    void ValRun(const ValBatch& batch) {
        const auto from = std::chrono::steady_clock::now();
        for (u32 i = 0; i < batch.n; ++i) {
            const ValAnswer& v = batch.a[i];
            std::vector<std::shared_ptr<MapEvent>> due;
            {
                std::scoped_lock lock{queue_mutex};
                const auto end = queued.lower_bound(v.seq);
                for (auto it = queued.begin(); it != end; it = queued.erase(it)) due.push_back(std::move(it->second));
            }
            for (const auto& q : due) {
                Add(queued_applied);
                Apply(*q);
            }
            const void* truth = nullptr;
            if (v.kind == 0) {
                if (!s10_held.empty()) { // a lower job's intent waits: the books are not that job's yet
                    Add(val_held);
                    continue;
                }
                auto it = s10_map.upper_bound(v.address); // as RegionOver: the extent holding the start, else the next one met
                VAddr at = 0;
                bool hit = false;
                if (it != s10_map.begin() && std::prev(it)->second > v.address) {
                    at = std::prev(it)->first, hit = true;
                } else if (it != s10_map.end() && it->first < v.address + v.size) {
                    at = it->first, hit = true;
                }
                if (hit) {
                    const auto p = s11_ptrs.find(at);
                    truth = p != s11_ptrs.end() ? p->second : nullptr;
                }
            } else {
                auto it = v1_map.upper_bound(v.address); // as MirrorHolding: the entry holding the whole range
                if (it != v1_map.begin()) {
                    --it;
                    if (v.address + v.size <= it->second.first) truth = it->second.second;
                }
            }
            Add(val_checked[v.kind]);
            if (truth != v.answer) {
                Add(val_differs[v.kind]);
                static std::atomic<u32> logged{};
                if (logged.fetch_add(1, std::memory_order_relaxed) < 8) {
                    LOG_WARNING(Render_Vulkan,
                                "FEAT-SGT-079 validate: job {}'s {} answer at {:#x}+{:#x} differs from the "
                                "sequencer's books in replay order",
                                batch.job, v.kind == 0 ? "region" : "mirror", v.address, v.size);
                }
            }
        }
        Add(val_seq_ns, MapNs(from));
    }
    void V1Flush(V1View& v) {
        if (v.lookups) Add(v1_lookups, std::exchange(v.lookups, 0));
        if (v.outside) Add(v1_outside, std::exchange(v.outside, 0));
        if (v.stale) Add(v1_stale, std::exchange(v.stale, 0));
        if (v.checks) Add(v1_checks, std::exchange(v.checks, 0));
        if (v.differs) Add(v1_differs, std::exchange(v.differs, 0));
        if (v.off_lookups) Add(v1_off_lookups, std::exchange(v.off_lookups, 0));
    }
    /// Sequencer: a mirror intent met in replay order, applied to its own index.
    void V1Apply(const std::shared_ptr<const V1Intent>& in) {
        const auto from = std::chrono::steady_clock::now();
        bool matched = true;
        for (const auto& [lo, hi, ptr] : in->removed) {
            const auto it = v1_map.find(lo);
            if (it == v1_map.end() || it->second.first != hi || it->second.second != ptr) matched = false;
            // free24: only the entry it took out (another Mirror put in there since by a lower job stays).
            if (it != v1_map.end() && it->second.second == ptr) v1_map.erase(it);
        }
        for (const auto& [lo, hi, ptr] : in->added) {
            if (v1_map.contains(lo)) matched = false;
            v1_map[lo] = {hi, ptr};
        }
        if (!matched) Add(v1_mismatch);
        if (in->job != 0 && in->in_ring) { // queued ones are met by seq
            if (in->job < v1_max_job) {
                Add(v1_out_of_order);
            } else {
                v1_max_job = in->job;
            }
        }
        Add(v1_applied);
        // free24: the live index after the highest intent applied, as a map (set below if the log empties).
        if (in->full && in->arrival > v1_full_seq) {
            v1_full_seq = in->arrival;
            v1_full = in->full;
        }
        V1Map full_map;
        if (v1_full) {
            for (const auto& [lo, hi, ptr] : *v1_full) full_map[lo] = {hi, ptr};
        }
        auto snapshot = std::make_shared<const V1Map>(v1_map);
        {
            std::scoped_lock lock{v1_mutex};
            v1_log.erase(in->seq);
            if (v1_full && v1_log.empty()) { // every intent published is applied: the live index's state
                Add(v1_resyncs);
                if (full_map != v1_map) {
                    Add(v1_resync_differs);
                    v1_map = std::move(full_map);
                    snapshot = std::make_shared<const V1Map>(v1_map);
                }
            }
            v1_snapshot = std::move(snapshot);
            v1_version.fetch_add(1, std::memory_order_release);
        }
        Add(v1_ns, MapNs(from));
    }
    /// Sequencer: a logged generation bump is dropped once every job below its own is recorded
    /// (no reader can leave it out then); one older than the job books' reach, or with no job
    /// books, is dropped too (counted).
    static void V1GenSweep() {
        V1GenBook& g = g_v1_gen;
        if (g.logged.load(std::memory_order_relaxed) == 0) return;
        const auto from = std::chrono::steady_clock::now();
        {
            std::scoped_lock lock{g.m};
            for (auto it = g.log.begin(); it != g.log.end();) {
                const u64 job = it->second.job;
                const bool known = MapPipe::JobBooksOn() &&
                                   MapPipe::JobsTaken() - job < MapPipe::JobBooksWindow() / 2;
                bool all = true;
                for (u32 o = 0; known && o < MapPipe::OwnerCount(); ++o) {
                    all &= MapPipe::OwnerJobsDone(o) >= MapPipe::OwnerJobsBefore(o, job);
                }
                if (known && !all) {
                    ++it; // a job below its own is not recorded yet
                    continue;
                }
                if (!known) g.fold_unsure.fetch_add(1, std::memory_order_relaxed);
                it = g.log.erase(it);
                g.folded.fetch_add(1, std::memory_order_relaxed);
            }
            u64 top = 0;
            for (const auto& [seq, e] : g.log) top = std::max(top, e.job);
            g.max_job.store(top, std::memory_order_release);
            if (g.logged.exchange(g.log.size(), std::memory_order_release) != g.log.size()) {
                g.version.fetch_add(1, std::memory_order_release);
            }
        }
        g.seq_ns.fetch_add(MapNs(from), std::memory_order_relaxed);
    }

    /// The extents an intent takes out are all in the sequencer's map.
    bool S10Ready(const S10Intent& in) const {
        for (const auto& [b, e] : in.removed) {
            const auto it = s10_map.find(b);
            if (it == s10_map.end() || it->second != e) return false;
        }
        return true;
    }
    /// Sequencer: an intent met in replay order. One that takes out an extent a later intent in
    /// the log puts in (the fallback: a lower job changed what a higher job made) waits for it.
    /// A held intent may go once its extents are in and no earlier held one of its job waits.
    bool S10HeldGoes(size_t index) const {
        const S10Intent& in = *s10_held[index];
        for (size_t i = 0; i < index; ++i) {
            if (in.job != 0 && s10_held[i]->job == in.job) return false;
        }
        return S10Ready(in);
    }
    void S10Apply(const std::shared_ptr<const S10Intent>& in, bool from_held = false) {
        const auto from = std::chrono::steady_clock::now();
        // A job's intents stay in order: one met while an earlier one of its job is held waits
        // too (a merge is two intents: its old extents out, then the new one in).
        if (!from_held && in->job != 0 &&
            std::ranges::any_of(s10_held, [&](const auto& held) { return held->job == in->job; })) {
            Add(s10_held_count);
            s10_held.push_back(in);
            s10_held_now.store(s10_held.size(), std::memory_order_relaxed);
            Add(s10_ns, MapNs(from));
            return;
        }
        if (!S10Ready(*in) && !from_held) {
            bool pending = false;
            {
                std::scoped_lock lock{s10_mutex};
                for (const auto& [seq, other] : s10_log) {
                    if (other == in) continue;
                    for (const auto& extent : other->added) {
                        pending |= std::ranges::find(in->removed, extent) != in->removed.end();
                    }
                }
            }
            if (pending) {
                Add(s10_held_count);
                s10_held.push_back(in);
                s10_held_now.store(s10_held.size(), std::memory_order_relaxed);
                Add(s10_ns, MapNs(from));
                return;
            }
        }
        bool matched = true;
        for (const auto& [b, e] : in->removed) matched &= S10Remove(s10_map, b, e);
        for (const auto& [b, e] : in->added) matched &= S10Add(s10_map, b, e);
        if (!matched) Add(s10_mismatch);
        if (in->s11) { // FEAT-SGT-079 (S11): the Regions, as the extents
            for (const auto& extent : in->removed) s11_ptrs.erase(extent.first);
            for (size_t i = 0; i < in->added.size() && i < in->added_ptrs.size(); ++i) {
                s11_ptrs[in->added[i].first] = in->added_ptrs[i];
            }
        }
        if (in->job != 0 && in->in_ring && !from_held) { // queued ones are met by seq
            if (in->job < s10_max_job) {
                Add(s10_out_of_order);
            } else {
                s10_max_job = in->job;
                s12_max_job.store(in->job, std::memory_order_relaxed); // FEAT-SGT-079 (S12)
            }
        }
        Add(s10_applied);
        {
            auto snapshot = std::make_shared<const S10Map>(s10_map);
            if (in->s11) s14_applied += in->taken_in; // FEAT-SGT-079 (S14)
            auto ptr_snapshot = in->s11 ? std::make_shared<const S11Ptrs>(s11_ptrs) : nullptr;
            std::scoped_lock lock{s10_mutex};
            s10_log.erase(in->seq);
            s10_snapshot = std::move(snapshot);
            if (ptr_snapshot) s11_ptr_snapshot = std::move(ptr_snapshot); // FEAT-SGT-079 (S11)
            s14_taken_snapshot = s14_applied; // FEAT-SGT-079 (S14)
            s10_version.fetch_add(1, std::memory_order_release);
        }
        if (in->s11 && !in->removed.empty()) S12Applied(in->seq); // FEAT-SGT-079 (S12)
        Add(s10_ns, MapNs(from));
        // Held intents whose extents are now all in.
        for (bool again = true; again;) {
            again = false;
            for (auto it = s10_held.begin(); it != s10_held.end(); ++it) {
                if (S10HeldGoes(size_t(it - s10_held.begin()))) {
                    const auto held = std::move(*it);
                    s10_held.erase(it);
                    s10_held_now.store(s10_held.size(), std::memory_order_relaxed);
                    S10Apply(held, true);
                    again = true;
                    break;
                }
            }
        }
    }

    static size_t SlotOf(u64 key) {
        return size_t((key * 0x9E3779B97F4A7C15ull) >> (64 - MapSlotBits));
    }
    static u64 PageKey(u8 book, VAddr page) {
        return (page & ~VAddr{0xfff}) | VAddr(book + 1);
    }
    static u32 Thread() {
        if (!t_ctx) return 2;
        return !MapPipe::JobItem() && MapPipe::JobNumber() != 0 ? 0 : 1;
    }
    static MapWriter Writer() {
        MapWriter w;
        if (!t_ctx || MapPipe::JobItem()) return w;
        w.job = MapPipe::JobNumber();
        if (w.job == 0) return w;
        w.owner = MapDealOwner(w.job);
        w.idx = MapPipe::OwnerJobsBefore(w.owner, w.job);
        return w;
    }
    const MapReader* Reader() {
        if (!t_ctx || MapPipe::JobItem()) return nullptr;
        const u64 job = MapPipe::JobNumber();
        if (job == 0) return nullptr;
        MapReader& r = t_map_reader;
        if (r.job != job) {
            r.job = job;
            r.ahead = false;
            const u64 ahead = MapPipe::JobAheadOf(job) & 0xffffffff;
            if (ahead != 0 && MapPipe::OwnerCount() > MapOwnersMax) {
                Add(owners_over);
            } else if (ahead != 0) {
                r.ahead = true;
                r.me = MapDealOwner(job);
                r.owners = u8(std::min<u32>(MapPipe::OwnerCount(), MapOwnersMax)); // free52
                r.sampled = true;
                const u64 run = MapPipe::JobInfoOf(job) >> 8;
                for (u32 o = 0; o < r.owners; ++o) {
                    const u64 before = MapPipe::OwnerJobsBefore(o, job);
                    r.before[o] = before;
                    r.upper[o] = before - std::min(before, ahead);
                    u64 done = 0;
                    if (o == r.me) {
                        r.low[o] = before;
                    } else if (MapPipe::AheadRunDone(run, o, done)) {
                        r.low[o] = std::max(r.upper[o], done);
                    } else {
                        r.low[o] = before; // no sample: none counted as not done
                        r.sampled = false;
                    }
                }
                Add(jobs_checked[r.me]);
                if (!r.sampled) Add(jobs_unsampled);
            }
        }
        if (!r.ahead) return nullptr;
        Add(reads_checked[r.me]);
        return &r;
    }
    void Distinct(std::unordered_set<u64>& set, u8 book, u64 key) {
        std::scoped_lock lock{distinct_mutex};
        if (set.size() >= MapDistinctCap) {
            Add(distinct_over);
            return;
        }
        set.insert(u64(book) << 56 ^ key);
    }
    void ReadEvent(u32 c, u8 book, u8 use, u8 repair, u64 key) {
        const u8 u = use == MapValue ? 0 : use == MapBooksOnly ? 2 : 1;
        const u8 rep = use == MapBooksOnly ? 3 : repair;
        for (u32 d = 0; d < 2; ++d) {
            if (c > d) {
                Add(reads[d][book][u][rep]);
                Distinct(read_keys[d], book, key);
            }
        }
    }
    void Stamp(u8 book, VAddr page, const MapWriter& w, bool changed) {
        const u64 key = PageKey(book, page);
        Slot& s = slots[SlotOf(key)];
        if (s.key.load(std::memory_order_relaxed) != key) {
            s.key.store(key, std::memory_order_relaxed);
            for (u32 o = 0; o < MapOwnersMax; ++o) {
                s.job[o].store(0, std::memory_order_relaxed);
                s.idx[o].store(0, std::memory_order_relaxed);
                s.flags[o].store(0, std::memory_order_relaxed);
            }
        }
        if (w.owner >= MapOwnersMax) {
            s.last.store(0xff, std::memory_order_relaxed);
            return;
        }
        s.job[w.owner].store(w.job, std::memory_order_relaxed);
        s.idx[w.owner].store(w.idx, std::memory_order_relaxed);
        s.flags[w.owner].store(changed ? 1 : 0, std::memory_order_relaxed);
        s.last.store(w.owner, std::memory_order_relaxed);
        Counter& newest = page_last[book][w.owner];
        if (newest.load(std::memory_order_relaxed) < w.idx + 1) {
            newest.store(w.idx + 1, std::memory_order_relaxed);
        }
    }
    bool PageWritten(const MapReader& r, u8 book) const {
        for (u32 o = 0; o < r.owners; ++o) {
            if (o != r.me && page_last[book][o].load(std::memory_order_relaxed) > r.upper[o]) {
                return true;
            }
        }
        return false;
    }
    void ReadPage(const MapReader& r, u8 book, VAddr page, u8 use) {
        const u64 key = PageKey(book, page);
        Slot& s = slots[SlotOf(key)];
        if (s.key.load(std::memory_order_relaxed) != key) return;
        const u8 last = s.last.load(std::memory_order_relaxed);
        for (u8 o = 0; o < r.owners; ++o) {
            const u64 job = s.job[o].load(std::memory_order_relaxed);
            const u32 c = MapConflict(r, o, job, s.idx[o].load(std::memory_order_relaxed));
            if (c == 0) continue;
            const u8 f = s.flags[o].load(std::memory_order_relaxed);
            u8 now = f;
            for (u32 d = 0; d < 2; ++d) {
                if (c > d && !(f & (2 << d))) { // the write, read ahead: counted once
                    now |= u8(2 << d);
                    Add(converse[d][book]);
                    Distinct(write_keys[d], book, page);
                }
            }
            if (now != f) s.flags[o].store(now, std::memory_order_relaxed);
            if (o == last) ReadEvent(c, book, use, (f & 1) ? 1 : 0, page);
        }
    }
    void Log(u8 change, VAddr begin, VAddr end, const MapWriter& w) {
        std::scoped_lock lock{log_mutex};
        LogEntry& e = log[log_count % MapLogSize];
        e = LogEntry{.seq = ++log_count, .job = w.job, .idx = w.idx, .begin = begin, .end = end,
                     .change = change, .owner = w.owner};
        if (w.owner < MapOwnersMax && log_last[w.owner].load(std::memory_order_relaxed) < w.idx + 1) {
            log_last[w.owner].store(w.idx + 1, std::memory_order_relaxed);
        }
    }
    void ReadStructure(const MapReader& r, VAddr begin, VAddr end, u8 use) {
        bool written = false;
        for (u32 o = 0; o < r.owners; ++o) {
            written |= o != r.me && log_last[o].load(std::memory_order_relaxed) > r.upper[o];
        }
        if (!written || begin >= end) return;
        std::scoped_lock lock{log_mutex};
        bool newest = true;
        u32 left = 0; // other owners whose older changes all lie before the anchor
        for (u32 o = 0; o < r.owners; ++o) left += o != r.me;
        std::array<bool, MapOwnersMax> passed{};
        const u64 n = std::min<u64>(log_count, MapLogSize);
        for (u64 i = 0; i < n && left != 0; ++i) {
            LogEntry& e = log[(log_count - 1 - i) % MapLogSize];
            if (e.owner < MapOwnersMax && e.owner != r.me && e.job != 0 && e.job < r.job &&
                e.idx < r.upper[e.owner]) {
                if (!passed[e.owner]) {
                    passed[e.owner] = true;
                    --left;
                }
                continue;
            }
            if (e.begin >= end || e.end <= begin) continue;
            const u32 c = MapConflict(r, e.owner, e.job, e.idx);
            const u8 book = e.change >= MapMirrorMade ? MapMirrors : MapRegions;
            if (newest) { // what the read finds is the newest change over it
                newest = false;
                if (c != 0) {
                    // The design's repair table: a lower job's mirror make needs none (the read
                    // binds in place, as it did); a make met by another owner's region make of
                    // different extents (the two would merge into a region neither recorded)
                    // cannot be copied right; the rest are copies between lists.
                    const bool other_extents = e.begin != begin || e.end != end;
                    const u8 repair = e.change == MapMirrorMade ? 0
                                      : use == MapMake && e.change <= MapRegionMerged && other_extents ? 2
                                                                                                       : 1;
                    ReadEvent(c, book, use, repair, e.seq);
                }
            }
            for (u32 d = 0; d < 2; ++d) {
                if (c > d && !(e.counted & (1 << d))) {
                    e.counted |= u8(1 << d);
                    Add(converse[d][book]);
                    Distinct(write_keys[d], book, e.seq);
                }
            }
        }
    }
    void PicRead() {
        Add(pic_reads[std::min<u8>(t_map_pic, 2)][std::min<u8>(t_map_route, 2)]);
    }

    // The sequencer's side.
    void Run(const std::shared_ptr<MapEvent>& e, vk::CommandBuffer cmd = {}) {
        if (g_v1_generations.load(std::memory_order_relaxed)) [[unlikely]] V1GenSweep(); // FEAT-SGT-079 (S16)
        const auto from = std::chrono::steady_clock::now();
        std::vector<std::shared_ptr<MapEvent>> due;
        {
            std::scoped_lock lock{queue_mutex};
            const auto end = queued.lower_bound(e->seq);
            for (auto it = queued.begin(); it != end; it = queued.erase(it)) {
                due.push_back(std::move(it->second));
            }
        }
        for (const auto& q : due) {
            Add(queued_applied);
            Apply(*q);
        }
        if (e->seq < last_seq) {
            Add(went_back); // replayed after a change numbered later
        } else {
            last_seq = e->seq;
        }
        Apply(*e, cmd);
        Add(shadow_ns, MapNs(from));
    }
    void Apply(const MapEvent& e, vk::CommandBuffer cmd = {}) {
        switch (e.kind) {
        case MapEvent::Set:
            for (const VAddr page : e.pages) {
                if (e.book == MapRegionDirty || e.book == MapMirrorDirty) {
                    auto& dirty = e.book == MapRegionDirty ? rdirty : mdirty;
                    const auto [it, fresh] = dirty.try_emplace(page, e.seq, e.seq);
                    if (!fresh) it->second.second = e.seq;
                    auto& copied = placed[e.book == MapRegionDirty ? 0 : 1]; // FEAT-SGT-079 (S9)
                    if (!copied.empty()) copied.erase(page);
                }
                if (e.book == MapGpuPages) gpu.insert(page);
            }
            break;
        case MapEvent::Clear:
            for (const VAddr page : e.pages) {
                if (e.book == MapRegionDirty) rdirty.erase(page), placed[0].erase(page);
                if (e.book == MapMirrorDirty) mdirty.erase(page), placed[1].erase(page);
                if (e.book == MapCpuPages) cpu.erase(page);
                if (e.book == MapGpuPages) gpu.erase(page);
                if (e.book == MapDownloads) dl.erase(page);
            }
            break;
        case MapEvent::Range:
            if (e.book == MapRegionDirty) MapEraseIn(rdirty, e.a, e.b), MapEraseIn(placed[0], e.a, e.b);
            if (e.book == MapMirrorDirty) MapEraseIn(mdirty, e.a, e.b), MapEraseIn(placed[1], e.a, e.b);
            if (e.book == MapCpuPages) MapEraseIn(cpu, e.a, e.b);
            if (e.book == MapGpuPages) MapEraseIn(gpu, e.a, e.b);
            if (e.book == MapDownloads) MapEraseIn(dl, e.a, e.b);
            break;
        case MapEvent::Downloads:
            for (const auto& [page, from, to] : e.marks) dl[page].push_back({e.seq, from, to});
            break;
        case MapEvent::Take:
            if (e.take && e.take->real) {
                TakeReal(*e.take, cmd); // FEAT-SGT-079 (S9)
            } else if (e.take) {
                Take(*e.take);
            }
            break;
        case MapEvent::Structure: // FEAT-SGT-079 (S10): a region map intent, in replay order
            if (e.intent) S10Apply(e.intent);
            if (e.mirror) V1Apply(e.mirror); // FEAT-SGT-079 (S16): a mirror index intent
            break;
        case MapEvent::Use: { // FEAT-SGT-079 (S9): a user that found nothing to copy in its range
            const u32 m = e.book == MapMirrorDirty ? 1 : 0;
            const auto& dirty = m ? mdirty : rdirty;
            Add(s9_uses[m]);
            for (auto it = dirty.lower_bound(e.a); it != dirty.end() && it->first < e.b; ++it) {
                if (it->second.first < e.seq) { // filed before this user, and not copied
                    Add(s9_use_early[m]);
                    break;
                }
            }
            break;
        }
        default:
            break;
        }
    }
    /// The page set the sequencer would take: pages filed before the recorder's take, in its
    /// range, from its own book; compared with what the recorder took.
    std::vector<VAddr> TakeSet(const MapTakeNote& t, std::map<VAddr, std::pair<u64, u64>>& dirty) {
        const u32 m = t.mirror ? 1 : 0;
        Add(takes[m]);
        Add(take_pages[m], t.pages.size());
        std::vector<VAddr> chosen;
        for (auto it = dirty.lower_bound(t.begin); it != dirty.end() && it->first < t.end;) {
            if (it->second.first >= t.take_seq) {
                ++it; // filed after the take: still dirty, as on the recorder
            } else if (it->second.second > t.take_seq) {
                chosen.push_back(it->first); // and filed again after it: dirty again
                it->second.first = it->second.second;
                ++it;
            } else {
                chosen.push_back(it->first);
                it = dirty.erase(it);
            }
        }
        std::vector<VAddr> skip, extra;
        std::ranges::set_difference(t.pages, chosen, std::back_inserter(skip));
        std::ranges::set_difference(chosen, t.pages, std::back_inserter(extra));
        if (!skip.empty() || !extra.empty()) Add(set_differs[m]);
        Add(would_skip[m], skip.size());
        Add(would_add[m], extra.size());
        if (!t.pages.empty() && skip.size() == t.pages.size()) Add(slot_skips[m]);
        return chosen;
    }
    void Take(const MapTakeNote& t) {
        if (t.mirror) {
            TakeSet(t, mdirty);
            return;
        }
        TakeSet(t, rdirty);
        // The copy kind per page from its own G books, as regions.cpp's refresh decides it.
        for (size_t i = 0; i < t.pages.size() && i < t.kinds.size(); ++i) {
            const VAddr page = t.pages[i];
            std::vector<std::pair<VAddr, VAddr>> downloads;
            if (const auto it = dl.find(page); it != dl.end()) {
                auto& marks_here = it->second;
                std::erase_if(marks_here, [&](const auto& m) {
                    if (m[0] >= t.consume_seq) return false; // marked after the recorder took them
                    Native::AddPageDownloadRange(downloads, m[1], m[2]);
                    return true;
                });
                if (marks_here.empty()) dl.erase(it);
            }
            const auto known = cpu.find(page);
            const bool was_recent = known != cpu.end() && t.frame >= known->second &&
                                    t.frame - known->second <= 600;
            const bool gpu_wrote = gpu.erase(page) != 0;
            const u64 page_bytes = std::min<u64>(4096, t.limit - page);
            const u8 facts = t.facts[i];
            const u8 kind = MapCopyKind(facts, t.flags, was_recent, gpu_wrote, downloads, page, page_bytes);
            Add(kind_pages);
            if (kind != t.kinds[i]) Add(kind_differs);
            if (t.live_kinds[i] != t.kinds[i]) Add(model_differs);
            if (!(facts & MapTakeNote::Remapped) && !(facts & MapTakeNote::OpenedAhead) &&
                (downloads.empty() || (facts & MapTakeNote::Before))) {
                cpu[page] = t.frame;
            }
            if ((kind & 7) == 5 && (facts & MapTakeNote::Changed)) cpu[page] = t.frame;
        }
    }

    /// FEAT-SGT-079 (S9): the changed runs of a page against its snapshot, as regions.cpp's
    /// refresh finds them (16-byte pieces, gaps under 64 bytes joined).
    static void Runs(const u8* now, const u8* before, u64 page_bytes, std::vector<std::pair<u16, u16>>& out) {
        constexpr u64 Piece = 16;
        if (std::memcmp(now, before, page_bytes) == 0) return;
        u64 run_begin = 0, run_end = 0;
        bool in_run = false;
        for (u64 at = 0; at < page_bytes; at += Piece) {
            const u64 n = std::min(Piece, page_bytes - at);
            if (std::memcmp(now + at, before + at, n) == 0) continue;
            if (in_run && at - run_end < 64) {
                run_end = at + n;
                continue;
            }
            if (in_run) out.emplace_back(u16(run_begin), u16(run_end - run_begin));
            in_run = true;
            run_begin = at;
            run_end = at + n;
        }
        if (in_run) out.emplace_back(u16(run_begin), u16(run_end - run_begin));
    }

    /// FEAT-SGT-079 (S9): a page ticket's slot, met in replay order. The pages the sequencer's
    /// own dirty book has due for the take are copied here, each by the kind its own cpu_pages,
    /// gpu_pages and downloaded_ranges books give; the rest are skipped. The recorder's old
    /// choice is the shadow. Only the ticket and these books are touched.
    void TakeReal(const MapTakeNote& t, vk::CommandBuffer cmd) {
        const auto from = std::chrono::steady_clock::now();
        const u32 m = t.mirror ? 1 : 0;
        auto& dirty = t.mirror ? mdirty : rdirty;
        const std::vector<VAddr> chosen = TakeSet(t, dirty);
        Add(s9_slots[m]);
        u64 copied_pages = 0, copied_bytes = 0;
        const auto copy = [&](const MapTakeNote::Copy& c, VAddr lo, VAddr hi) {
            lo = std::max(lo, c.at);
            hi = std::min(hi, c.at + c.size);
            if (lo >= hi || !cmd) return;
            cmd.copyBuffer(c.src, t.dst,
                           vk::BufferCopy{.srcOffset = c.src_offset + (lo - c.at),
                                          .dstOffset = lo - t.base,
                                          .size = hi - lo});
            copied_bytes += hi - lo;
        };
        const auto note_placed = [&](VAddr page) {
            if (dirty.contains(page)) return; // filed again after the take: due again, rightly
            if (placed[m].size() >= (size_t{1} << 20)) placed[m].clear();
            if (!placed[m].insert(page).second) Add(s9_twice[m]);
        };
        {
            std::vector<VAddr> missing;
            std::ranges::set_difference(chosen, t.pages, std::back_inserter(missing));
            Add(s9_missing[m], missing.size());
        }
        if (t.mirror) {
            std::vector<VAddr> due;
            std::ranges::set_intersection(t.pages, chosen, std::back_inserter(due));
            Add(s9_skipped[m], t.pages.size() - due.size());
            if (due.size() != t.pages.size() && LostCopiesKept()) { // FEAT-SGT-079 (free10): as regions
                Add(s9_kept[m], t.pages.size() - due.size());
                for (const auto& c : t.mirror_copies) copy(c, c.at, c.at + c.size);
            } else if (due.size() == t.pages.size()) {
                for (const auto& c : t.mirror_copies) copy(c, c.at, c.at + c.size);
            } else {
                for (const auto& c : t.mirror_copies) {
                    for (auto it = std::ranges::lower_bound(due, c.at & ~VAddr{0xfff});
                         it != due.end() && *it < c.at + c.size; ++it) {
                        copy(c, *it, *it + 4096);
                    }
                }
            }
            for (const VAddr page : due) note_placed(page);
            copied_pages = due.size();
        } else {
            std::vector<size_t> download_pages;
            for (size_t i = 0; i < t.pages.size() && i < t.data.size() && i < t.kinds.size(); ++i) {
                const VAddr page = t.pages[i];
                if (!std::ranges::binary_search(chosen, page)) {
                    Add(s9_skipped[m]);
                    // FEAT-SGT-079 (free10): with draws out of turn (FREE=2 or 3) the book's events
                    // carry arrival numbers, not job order, and a page the recorder found due is
                    // met as "filed after the take" (free9 run: 10 to 46 such pages per 10 s at level
                    // 3, 0 at level 1). The ticket's page is copied with the recorder's own choice
                    // and material (as before S9); the book keeps it dirty for a later take.
                    if (!LostCopiesKept()) continue;
                    Add(s9_kept[m]);
                    const MapTakeNote::PageData& kd = t.data[i];
                    const u64 kept_bytes = std::min<u64>(4096, t.limit - page);
                    const u8 kept_kind = t.kinds[i];
                    const auto kept_snap = [&](u64 off, u64 len) {
                        if (kept_kind & 16) return; // the whole page comes from its download
                        copy({kd.upload, kd.upload_offset, page, kept_bytes}, page + off, page + off + len);
                    };
                    switch (kept_kind & 7) {
                    case 1:
                    case 4:
                        kept_snap(0, kept_bytes);
                        break;
                    case 2:
                        for (const auto& c : kd.whole) copy(c, c.at, c.at + c.size);
                        break;
                    case 5:
                        for (const auto& [off, len] : kd.runs) kept_snap(off, len);
                        break;
                    default:
                        break;
                    }
                    if ((kept_kind & 7) != 1 && (kept_kind & 8)) download_pages.push_back(i);
                    ++copied_pages;
                    continue;
                }
                const MapTakeNote::PageData& d = t.data[i];
                std::vector<std::pair<VAddr, VAddr>> downloads;
                if (const auto it = dl.find(page); it != dl.end()) {
                    auto& marks_here = it->second;
                    std::erase_if(marks_here, [&](const auto& mark) {
                        if (mark[0] >= t.consume_seq) return false; // marked after the recorder took them
                        Native::AddPageDownloadRange(downloads, mark[1], mark[2]);
                        return true;
                    });
                    if (marks_here.empty()) dl.erase(it);
                }
                const auto known = cpu.find(page);
                const bool was_recent = known != cpu.end() && t.frame >= known->second &&
                                        t.frame - known->second <= 600;
                const bool gpu_wrote = gpu.erase(page) != 0;
                const u64 page_bytes = std::min<u64>(4096, t.limit - page);
                const u8 facts = t.facts[i];
                u8 kind = MapCopyKind(facts, t.flags, was_recent, gpu_wrote, downloads, page, page_bytes);
                Add(s9_kind_pages);
                Add(kind_pages);
                if (kind != t.kinds[i]) {
                    Add(s9_kind_differs);
                    Add(kind_differs);
                }
                if (t.live_kinds[i] != t.kinds[i]) {
                    Add(s9_model_differs);
                    Add(model_differs);
                }
                // What the ticket carries for this kind; else the recorder's own choice, whose
                // material it always carries (counted: must be 0).
                const u8 base = kind & 7;
                const bool snapshot = (base == 1 || base == 4 || base == 5) && !(kind & 16);
                bool ok = downloads == d.downloads && (!snapshot || d.upload) &&
                          (base != 2 || !d.whole.empty());
                std::vector<std::pair<u16, u16>> found;
                const std::vector<std::pair<u16, u16>>* runs = &d.runs;
                if (ok && base == 5 && !d.runs_known) {
                    if (t.bytes && i < t.before.size() && t.before[i]) {
                        Runs(t.bytes.get() + i * 4096, t.before[i]->data(), page_bytes, found);
                        runs = &found;
                        Add(s9_runs_here);
                    } else {
                        ok = false;
                    }
                }
                if (!ok) {
                    kind = t.kinds[i];
                    runs = &d.runs;
                    Add(s9_fallback);
                }
                const auto snap = [&](u64 off, u64 len) {
                    if (kind & 16) return; // the whole page comes from its download
                    copy({d.upload, d.upload_offset, page, page_bytes}, page + off, page + off + len);
                };
                switch (kind & 7) {
                case 1:
                case 4:
                    snap(0, page_bytes);
                    break;
                case 2:
                    for (const auto& c : d.whole) copy(c, c.at, c.at + c.size);
                    break;
                case 5:
                    for (const auto& [off, len] : *runs) snap(off, len);
                    break;
                default:
                    break;
                }
                if ((kind & 7) != 1 && (kind & 8)) download_pages.push_back(i);
                // Its books, as the recorder's refresh keeps cpu_pages.
                if (!(facts & MapTakeNote::Remapped) && !(facts & MapTakeNote::OpenedAhead) &&
                    (downloads.empty() || (facts & MapTakeNote::Before))) {
                    cpu[page] = t.frame;
                }
                if ((kind & 7) == 5 && !runs->empty()) cpu[page] = t.frame;
                note_placed(page);
                ++copied_pages;
            }
            if (!download_pages.empty() && cmd) {
                // PERF-SGT-446: all CPU copies first, one barrier, then the downloads over them.
                const vk::MemoryBarrier2 after_cpu_copy{
                    .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                    .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                    .dstAccessMask = vk::AccessFlagBits2::eTransferRead | vk::AccessFlagBits2::eTransferWrite};
                cmd.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &after_cpu_copy});
                for (const size_t i : download_pages) {
                    for (const auto& group : t.data[i].download_copies) {
                        for (const auto& c : group) copy(c, c.at, c.at + c.size);
                    }
                }
                Add(s9_download_pages, download_pages.size());
            }
        }
        if (copied_pages == 0) Add(s9_empty[m]);
        Add(s9_pages[m], copied_pages);
        Add(s9_bytes[m], copied_bytes);
        Add(s9_ns, MapNs(from));
    }
};

bool NativeRenderer::MapCountWanted() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_MAP");
        return env && env[0] == '1';
    }();
    return on;
}

NativeRenderer::MapBooks& NativeRenderer::Map() {
    static MapBooks* const books = new MapBooks(); // never freed: markers may run at teardown
    return *books;
}

u8 NativeRenderer::MapSetUse(u8 use) {
    return std::exchange(t_map_use, use);
}

u8 NativeRenderer::MapSetPic(u8 pic) {
    if (pic != MapPicNone && t_map_pic == MapPicNone) {
        MapBooks::Add(Map().pic_works[std::min<u8>(pic, 2)]);
    }
    return std::exchange(t_map_pic, pic);
}

u8 NativeRenderer::MapSetRoute(u8 route) {
    return std::exchange(t_map_route, route);
}

u8 NativeRenderer::MapCopyKind(u8 facts, u8 flags, bool was_recent, bool gpu_wrote,
                               const std::vector<std::pair<VAddr, VAddr>>& downloads, u64 page,
                               u64 page_bytes) {
    using N = MapTakeNote;
    const bool remapped = facts & N::Remapped, cpu_whole = facts & N::CpuWhole;
    const bool opened = facts & N::OpenedAhead, before = facts & N::Before;
    const bool download_only = !cpu_whole && (flags & N::ReuseDownload) && !remapped &&
                               downloads.size() == 1 && downloads.front().first == page &&
                               downloads.front().second == page + page_bytes;
    const u8 with = u8((!downloads.empty() && !cpu_whole ? 8 : 0) | (download_only ? 16 : 0));
    if (remapped && cpu_whole) return 1;
    if (remapped) return 2 | with;
    if (opened && !was_recent && !before) return 3 | with;
    if ((flags & N::ForceWhole) || !before ||
        ((flags & N::Writeback) && !opened &&
         (!was_recent || (!gpu_wrote && !(flags & N::CompareAll))))) {
        return 4 | with;
    }
    return 5 | with;
}

void NativeRenderer::MapStartWork(MapWorkClock& clock, bool mirror, u64 pages) {
    clock.n = this;
    clock.mirror = mirror;
    clock.pages = pages;
    clock.rendering = Ctx().stream.rendering; // the page work ends it
    clock.start = std::chrono::steady_clock::now();
}

void NativeRenderer::MapPageWorkDone(const MapWorkClock& clock) {
    MapBooks& b = Map();
    const u32 m = clock.mirror ? 1 : 0;
    MapBooks::Add(b.works[m]);
    MapBooks::Add(b.work_pages[m], clock.pages);
    MapBooks::Add(b.work_bytes[m], clock.bytes);
    MapBooks::Add(b.work_ns[m], MapNs(clock.start));
    if (clock.rendering) MapBooks::Add(b.work_ended[m]);
}

void NativeRenderer::MapChangeSlow(MapChange change, VAddr begin, VAddr end, u64 count) {
    MapBooks& b = Map();
    MapBooks::Add(b.changes[change][MapBooks::Thread()], count);
    if (change <= MapMirrorReplaced && change != MapRegionTakenIn) {
        b.Log(change, begin, end, MapBooks::Writer());
    }
}

void NativeRenderer::MapCountMarks(MapBook book, bool set, u64 pages) {
    MapBooks::Add(Map().marks[book][set ? 1 : 0][MapBooks::Thread()], pages);
}

void NativeRenderer::MapStampPage(MapBook book, VAddr page, bool changed) {
    Map().Stamp(book, page, MapBooks::Writer(), changed);
}

// FEAT-SGT-079 (free11): the map shadow's numbers by job, not by arrival, while draws may run out of
// turn (FREE=2 or 3; SHADGT_RECORDER_B_FREE_ARRIVAL_KEYS=1, a test: by arrival as in free10). A
// recorder in job j numbers its n-th event of that job j << 32 | n * 4096. Any other event (no
// job: CPU writes, the mapping thread, a recorder between jobs) is placed at the lowest job a
// recorder is in now, right after that job's last number so far (+1..4095): after what that job
// did before it, before what it does next and before every higher job. With no job running: at
// the next job not yet taken. The sequencer meets the owners' markers in job order, so the
// numbers it meets rise; in turn they keep arrival order as before. A job's events past 2^20
// keep its last number.
static bool MapJobKeys() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_FREE_ARRIVAL_KEYS");
        return Native::LockTime::FreeConfigured() >= 2 && !(env && env[0] == '1');
    }();
    return on;
}
static constexpr u64 MapKeyShift = 32, MapKeyStep = 4096;
static thread_local u64 t_map_key_job = 0;
static thread_local u64 t_map_key_n = 0;
/// free11: each running job's last number, by job % 64 (checked against the job it holds).
/// free12: every number given in a job's range (its own and the no-job ones placed there): the
/// highest, raised only (a CAS), so the no-job numbers are unique per job and never ratchet past it.
static std::array<std::atomic<u64>, 64> g_map_key_last{};
static thread_local u64 t_map_key_last_free = 0; ///< free11: a recorder's last number, either kind
/// FEAT-SGT-079 (free12): the no-job gaps: numbers past the next step of the job they were placed
/// in (more than 4,095 there while it issued nothing: must be 0), and numbers given while a higher
/// job ran (an upper bound on the writes filed before a take they may follow; not 0 while two
/// recorders are in different jobs: the must-be-0 for that stays S9's "not due" with S9_SKIP=1).
static std::atomic<u64> g_map_key_spill{0}, g_map_key_ahead{0};

/// free12: the next number in job `job`'s range at or after `from`, unique there.
static u64 MapKeyIn(u64 job, u64 from) {
    std::atomic<u64>& slot = g_map_key_last[job % 64];
    u64 cur = slot.load(std::memory_order_acquire);
    u64 key;
    bool spilled;
    do {
        const u64 start = cur >> MapKeyShift == job ? std::max(cur, from) : from;
        key = start + 1;
        spilled = (key & (MapKeyStep - 1)) == 0; // past 4,095: into the job's next step
        if (spilled) ++key;
    } while (!slot.compare_exchange_weak(cur, key, std::memory_order_acq_rel));
    if (spilled) g_map_key_spill.fetch_add(1, std::memory_order_relaxed); // after the job's next event
    return key;
}
/// free12: a job's own number recorded as its range's highest (raised only).
static void MapKeyRaise(u64 job, u64 key) {
    std::atomic<u64>& slot = g_map_key_last[job % 64];
    u64 cur = slot.load(std::memory_order_acquire);
    while ((cur >> MapKeyShift != job || cur < key) &&
           !slot.compare_exchange_weak(cur, key, std::memory_order_acq_rel)) {
    }
}

// FEAT-SGT-079 (free11): the cleared-meta book's job, under the same switch as the map keys.
u64 NativeRenderer::ClearedMetaJob() {
    if (!MapJobKeys()) return 0;
    return t_ctx && !MapPipe::JobItem() ? MapPipe::JobNumber() : 0;
}

// FEAT-SGT-079 (free13): fast clears decided by the sequencer (see NoteClearedMeta).
bool NativeRenderer::ClearsDownstream() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_FREE_CLEARS_HERE");
        return Native::LockTime::FreeConfigured() >= 2 && !(env && env[0] == '1');
    }();
    return on;
}

u64 NativeRenderer::NextClearSerial() {
    static std::atomic<u64> next{0};
    return next.fetch_add(1, std::memory_order_relaxed) + 1;
}

void NativeRenderer::NoteClearedMetaDownstream(VAddr address, bool from_dispatch) {
    Stream* const s = t_ctx ? &t_ctx->stream : nullptr;
    CommandRing* const ring = s && s->list ? s->cmd.Ring() : nullptr;
    if (IsOwnRing(ring)) {
        // A pass still open into the cleared target ends here: the next draw begins one, whose
        // replay takes the clear (a recorder-side take made the state differ, to the same end).
        if (s->rendering) {
            bool names = false;
            for (u32 i = 0; i < s->render.num_color_attachments; ++i) {
                names |= s->render.color_attachments[i].clear_meta == address;
            }
            names |= s->render.depth_stencil_attachment.clear_meta == address;
            if (names) EndRendering();
        }
        seq_clears.counts[0].fetch_add(1, std::memory_order_relaxed);
        const u64 job = ClearedMetaJob();
        ring->RecordMarker([this, address, job](Scheduler&) {
            LostBook::Add(LostBook::ClearSets); // FEAT-SGT-079 (free15)
            SeqClearSet(address, job);
        });
        return;
    }
    // No owner's ring open here: applied now, in arrival order (counted: must be 0).
    seq_clears.counts[1].fetch_add(1, std::memory_order_relaxed);
    if (Native::LockTime::Timed()) { // FEAT-SGT-079 (free39): which caller left it with no ring
        free39_counts[!s ? 0 : !s->list ? 1 : 2].fetch_add(1, std::memory_order_relaxed);
        if (from_dispatch) free39_counts[3].fetch_add(1, std::memory_order_relaxed);
    }
    LostBook::Add(LostBook::ClearSetsNoRing); // FEAT-SGT-079 (free15)
    SeqClearSet(address, 0);
}

// FEAT-SGT-079 (free13): SHADGT_RECORDER_B_FREE_HANDLES (see HandlesCheckStart).
namespace {
std::atomic<NativeRenderer*> g_handles_owner{nullptr}; ///< FEAT-SGT-079 (free14): the release hook's
} // namespace

void NativeRenderer::HandlesCheckStart(NativeRenderer* renderer) {
    // FEAT-SGT-079 (free25, SHADGT_LOST_CHECKPOINTS=1): the command checkpoints' job and recorder.
    // FEAT-SGT-079 (free54): also for the stall book's size watch (SHADGT_STALL_BOOK=1 or 2), set below.
    if (LostBook::CommandsOn() || LostBook::StallBookRequested()) {
        LostBook::job_of.store(+[]() -> u64 { return t_ctx && !MapPipe::JobItem() ? MapPipe::JobNumber() : 0; },
                               std::memory_order_release);
        LostBook::owner_of.store(+[]() -> u32 { return u32(ThreadOwner()); }, std::memory_order_release);
    }
    const char* env = std::getenv("SHADGT_RECORDER_B_FREE_HANDLES");
    const u32 level = Native::LockTime::FreeConfigured();
    // FEAT-SGT-079 (free14, SHADGT_RECORDER_B_RELEASE_BUMPS; on at a configured FREE of 2 or 3,
    // =0 off): a buffer released bumps the buffer generations as a change with no job (every job
    // sees it), before it is destroyed. A memo (GuestBuffer's, the order memo, the bind and route
    // memos) then never answers with a buffer released after it was made, whatever job reads it:
    // the generations read as of a job leave later jobs' bumps out, and the region, mirror and
    // view drops are such bumps, while the buffer's release is not as of any job. The hard
    // generation too: a revalidation (PERF-GT7-047) reads the change log, which a release is not in.
    const char* bumps_env = std::getenv("SHADGT_RECORDER_B_RELEASE_BUMPS");
    const bool bumps = bumps_env && *bumps_env ? bumps_env[0] == '1' : level == 2 || level == 3;
    if (bumps) {
        g_handles_owner.store(renderer, std::memory_order_release);
        Native::DeadHandles::g_release.store(+[](std::uint64_t handle) {
            NativeRenderer* const r = g_handles_owner.load(std::memory_order_acquire);
            if (!r) return;
            // The count, then the hard generation, then the generation: a reader between the two
            // bumps sees the generation unmoved, or (after both) a hard generation that stops a
            // revalidation; never a moved generation with the hard one as it was.
            // free47: sequentially consistent, against GuestBuffer's mark (it marks, then reads this count).
            release_bumped.fetch_add(1, std::memory_order_seq_cst);
            // FEAT-SGT-079 (free47, SHADGT_RECORDER_B_MEMO_MARKED=1): a buffer no GuestBuffer memo answered with
            // moves only the count every other memo over buffers adds (UnmarkedReleases).
            if (MemoMarkedOn() && !TakeMemoMark(handle)) {
                unmarked_releases.fetch_add(1, std::memory_order_acq_rel);
                return;
            }
            if (g_v1_generations.load(std::memory_order_relaxed)) {
                V1GenBumpNoJob(r->buffer_hard_generation.value, 1);
                V1GenBumpNoJob(r->buffer_generation.value, 0);
            } else {
                r->buffer_hard_generation.value.fetch_add(1, std::memory_order_acq_rel);
                r->buffer_generation.value.fetch_add(1, std::memory_order_acq_rel);
            }
        }, std::memory_order_release);
        Native::DeadHandles::release_bumps.store(true, std::memory_order_release);
        LOG_WARNING(Render_Vulkan, "FEAT-SGT-079 free14: SHADGT_RECORDER_B_RELEASE_BUMPS on (level {}): a buffer "
                                   "released is a change with no job for every buffer memo", level);
        if (MemoMarkedOn()) {
            LOG_WARNING(Render_Vulkan, "FEAT-SGT-079 free47: SHADGT_RECORDER_B_MEMO_MARKED on: only buffers a GuestBuffer "
                                       "memo answered with move the buffer generations when released; the others "
                                       "move the other memos' count");
        }
    }
    // FEAT-SGT-079 (free15, SHADGT_RECORDER_B_LOST_BOOK; on at a configured FREE of 2 or 3, =0 off):
    // the last submits' summaries, printed after a lost device (vk_lost_book.h).
    const char* book_env = std::getenv("SHADGT_RECORDER_B_LOST_BOOK");
    const bool book = book_env && *book_env ? book_env[0] == '1' : level == 2 || level == 3;
    LostBook::on.store(book, std::memory_order_release);
    // FEAT-SGT-079 (free54): with the stall book, each draw's and dispatch's size is watched at record time.
    LostBook::size_watch.store(book && LostBook::StallBookRequested(), std::memory_order_release);
    // FEAT-SGT-079 (free55): with the stall book, every queue operation outside the scheduler's submits is booked.
    LostBook::queue_ops_on.store(LostBook::StallBookRequested(), std::memory_order_release);
    // FEAT-SGT-079 (free55): the device's per-axis dispatch limit, for the size watch and the guard.
    if (renderer) {
        const auto& limits = renderer->r.instance.GetImageLimits();
        for (u32 axis = 0; axis < 3; ++axis) {
            LostBook::max_groups[axis].store(limits.maxComputeWorkGroupCount[axis], std::memory_order_relaxed);
        }
        if (LostBook::StallBookRequested()) {
            LOG_WARNING(Render_Vulkan, "FEAT-SGT-079 free55: this device's maxComputeWorkGroupCount {} x {} x {}; "
                                       "guest dispatches go to vkCmdDispatch as they are (neither split nor clamped)",
                        limits.maxComputeWorkGroupCount[0], limits.maxComputeWorkGroupCount[1],
                        limits.maxComputeWorkGroupCount[2]);
        }
        // FEAT-SGT-079 (free56): with the stall book, each list's life is checked (begin, end, run, pass depth) and,
        // with SHADGT_STALL_LOCATOR=N and the full book, the stuck-command locator's stamps are made.
        if (LostBook::StallBookRequested()) {
            LostBook::book_device = static_cast<VkDevice>(renderer->r.instance.GetDevice());
            LostBook::list_checks.store(true, std::memory_order_release);
            LostBook::LocatorStart(LostBook::book_device);
            LOG_WARNING(Render_Vulkan, "FEAT-SGT-079 free56: list life checks on (stall book){}",
                        LostBook::locator_on.load(std::memory_order_relaxed) ? "; stuck-command locator on"
                        : LostBook::LocatorEvery() != 0 && !LostBook::StallBookFull()
                            ? "; SHADGT_STALL_LOCATOR needs SHADGT_STALL_BOOK=1"
                            : "");
            if (LostBook::locator_on.load(std::memory_order_relaxed) && !book) {
                LOG_WARNING(Render_Vulkan, "FEAT-SGT-079 free56: the lost book is off (set SHADGT_RECORDER_B_LOST_BOOK=1 "
                                           "below FREE 2): no submits are sealed, so the locator has nothing to print");
            }
        }
    }
    LOG_WARNING(Render_Vulkan, "FEAT-SGT-079 free15: lost book {}, sequencer checkpoints {}, mark floor {}, "
                               "HUD layer clears by the sequencer {}", book ? "on" : "off",
                LostBook::checkpoints.load(std::memory_order_relaxed) ? "on" : "off", MarkFloorOn() ? "on" : "off",
                HudClearsBySequencer() ? "on" : "off");
    // FEAT-SGT-079 (free16, SHADGT_RECORDER_B_PUBLISH_ASK; on at a configured FREE of 2 or 3, =0 off): the
    // sequencer asks an owner it waits for to publish its open list (DrawPipe::AskPublish).
    const char* ask_env = std::getenv("SHADGT_RECORDER_B_PUBLISH_ASK");
    const bool ask = ask_env && *ask_env ? ask_env[0] == '1' : level == 2 || level == 3;
    if (ask && renderer) {
        publish_renderer.store(renderer, std::memory_order_release);
        AmdGpu::DrawPipe::publish_hook.store(&NativeRenderer::PublishAskedHook, std::memory_order_release);
    }
    // FEAT-SGT-079 (free17, SHADGT_RECORDER_B_MARK_BOOK; on at a configured FREE of 2 or 3, =0 off): owners'
    // marks derived from the mark book (DrawPipe::BookMark). The book itself and its must-be-0 check are
    // kept at FREE 2/3 either way.
    const char* book_mark_env = std::getenv("SHADGT_RECORDER_B_MARK_BOOK");
    const bool book_mark = BookKept() && !(book_mark_env && book_mark_env[0] == '0');
    AmdGpu::DrawPipe::book_on.store(book_mark, std::memory_order_release);
    LOG_WARNING(Render_Vulkan, "FEAT-SGT-079 free17: mark book {} (SHADGT_RECORDER_B_MARK_BOOK)",
                book_mark ? "on: marks from the book" : BookKept() ? "kept: free16's marks, checked" : "off");
    // FEAT-SGT-079 (free18, SHADGT_RECORDER_B_COMPOSE_HERE=1 off; on at a configured FREE of 2 or 3): the
    // scene/HUD role of a draw into a display by its job (ComposeByJob).
    const char* compose_env = std::getenv("SHADGT_RECORDER_B_COMPOSE_HERE");
    const bool compose_by_job = BookKept() && !(compose_env && compose_env[0] == '1');
    AmdGpu::DrawPipe::frame_book_on.store(compose_by_job, std::memory_order_release);
    LOG_WARNING(Render_Vulkan, "FEAT-SGT-079 free18: composition {} (SHADGT_RECORDER_B_COMPOSE_HERE), quiet hit "
                               "checks {} (SHADGT_RECORDER_B_QUIET_CHECK)",
                compose_by_job ? "by job" : "by arrival", QuietCheckOn() ? "on" : "off");
    // FEAT-SGT-079 (free19, at a configured FREE of 2 or 3): the hang report (StartHangWatch): no job
    // ended for 5 s prints each thread's where word once, then the owners' books.
    Native::LockTime::StartHangWatch(
        +[]() -> u64 {
            u64 done = 0;
            for (u32 o = 0; o < MapPipe::OwnerCount(); ++o) done += MapPipe::OwnerJobsDone(o);
            return done;
        },
        +[] {
            namespace L = Native::LockTime;
            std::fprintf(stderr, "[FEAT-SGT-079 free19]   draws without mutex running %u, gates up %u, jobs taken %llu\n",
                         L::FreeRunning(), L::g_free_gate.load(),
                         static_cast<unsigned long long>(MapPipe::JobsTaken()));
            for (u32 o = 0; o < MapPipe::OwnerCount(); ++o) { // every owner, however many
                std::fprintf(stderr,
                             "[FEAT-SGT-079 free19]   owner %u: jobs done %llu, mark %llu, book mark %llu, "
                             "publish asked %d\n",
                             o, static_cast<unsigned long long>(MapPipe::OwnerJobsDone(o)),
                             static_cast<unsigned long long>(MapPipe::OwnerMark(o)),
                             static_cast<unsigned long long>(MapPipe::BookMark(o)), int(MapPipe::PublishAsked(o)));
            }
        });
    // FEAT-SGT-079 (free18, at a configured FREE of 2 or 3): pictures stamped with the job that made them,
    // and a render target made where a later job already made a texture of guest memory counted (must be
    // 0: at level 1 the target's job comes first; that texture holds memory, not what the GPU drew).
    if (BookKept()) {
        Native::ImageRegistry::g_job_now.store(+[]() -> u64 {
            return t_ctx && !MapPipe::JobItem() ? MapPipe::JobNumber() : 0;
        }, std::memory_order_release);
        Native::ImageRegistry::g_target_behind.store(
            +[](const Native::ImageEntry& texture, const VideoCore::ImageInfo& target, u64 job) {
                if (target_behind.fetch_add(1, std::memory_order_relaxed) >= 8) return;
                LOG_ERROR(Render_Vulkan,
                          "FEAT-SGT-079 free18 target behind its texture: a render target at {:#x} ({}x{}, format {}) "
                          "made by job {} (owner {}) after a texture of guest memory there ({}x{}, made by the later "
                          "job {}, frame {})",
                          target.guest_address, target.size.width, target.size.height,
                          vk::to_string(target.pixel_format), job, ThreadOwner(), texture.info.size.width,
                          texture.info.size.height, texture.made_job, texture.made_frame);
            },
            std::memory_order_release);
    }
    LOG_WARNING(Render_Vulkan, "FEAT-SGT-079 free16: publish asks {} (SHADGT_RECORDER_B_PUBLISH_ASK), HUD layer "
                               "clears decided {} (SHADGT_RECORDER_B_HUD_CLEAR_HERE), mark floor {} (opt-in)",
                ask ? "on" : "off", HudClearsBySequencer() ? "by the sequencer" : "on the recorder",
                MarkFloorOn() ? "on" : "off");
    const bool on = env && *env ? env[0] == '1' : level == 2 || level == 3;
    if (!on) return;
    // free14: where the thread that takes a buffer or view out, or destroys it, is.
    Native::DeadHandles::g_context.store(+[](Native::DeadHandles::DeadInfo& out, bool unlink) {
        out.job = t_ctx && !MapPipe::JobItem() ? MapPipe::JobNumber() : 0;
        out.taken = MapPipe::JobsTaken();
        if (unlink) {
            out.rule_job = out.job;
            out.rule_taken = out.taken;
            out.rule_flight = MapPipe::FlightMark();
        }
        static thread_local const std::string name = Common::GetCurrentThreadName(); // once a thread
        out.thread = name;
        out.owner = ThreadOwner();
    }, std::memory_order_release);
    Native::DeadHandles::track.store(true, std::memory_order_release);
    CmdBuf::handle_check.store(&NativeRenderer::HandleCheck, std::memory_order_release);
    LOG_WARNING(Render_Vulkan, "FEAT-SGT-079 free13: SHADGT_RECORDER_B_FREE_HANDLES on (level {}): handles in "
                               "descriptor writes, attachments, copy destinations and binds are checked",
                level);
}

void NativeRenderer::HandlesCheckStop(NativeRenderer* renderer) {
    NativeRenderer* expected = renderer;
    if (g_handles_owner.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel)) {
        Native::DeadHandles::release_bumps.store(false, std::memory_order_release);
    }
}

void NativeRenderer::HandleCheck(u32 site, u64 handle, u32 index) {
    using C = CmdBuf;
    const bool replay = (site & C::HandleAtReplay) != 0;
    const u32 kind = site & 0xff;
    // Which dead set a handle is judged against: buffers, image views, images (free25d: copy, clear and
    // resolve destinations), or none (texel views: null only).
    const int dead_kind = kind == C::HandleDescBuffer || kind == C::HandleCopyDst || kind == C::HandleFillDst ||
                                  kind == C::HandleVertex || kind == C::HandleIndex
                              ? Native::DeadHandles::DeadBuffer
                          : kind == C::HandleDescView || kind == C::HandleAttachment ? Native::DeadHandles::DeadView
                          : kind == C::HandleImageDst || kind == C::HandleClearDst || kind == C::HandleResolveDst
                              ? Native::DeadHandles::DeadImage
                              : Native::DeadHandles::DeadOther;
    if (handle != 0 && !Native::DeadHandles::MayBeDead(handle, dead_kind)) return;
    bool dead = false;
    Native::DeadHandles::DeadInfo info{}; // FEAT-SGT-079 (free14): who let it go
    if (handle != 0) {
        dead = Native::DeadHandles::DeadWith(handle, dead_kind, info);
        if (!dead) return;
    }
    // Null is allowed by Vulkan in a descriptor (the null descriptor), an unused colour slot and a
    // vertex binding: counted, the first 4 logged. Null elsewhere and any dead handle: failures,
    // the first 8 of each (null, dead at record, dead at replay) logged.
    const bool null_allowed =
        !dead && (kind <= C::HandleDescTexel || kind == C::HandleAttachment || kind == C::HandleVertex);
    u32 book = 0;
    if (dead) {
        book = replay ? 3 : 2;
    } else {
        book = null_allowed ? 0 : 1;
    }
    handle_fail_counts[book].fetch_add(1, std::memory_order_relaxed);
    if (null_allowed) {
        // FEAT-SGT-079 (free15): by descriptor type (the site's type bits) and where checked.
        const u32 type = (site >> C::HandleTypeShift) & 0xf; // VkDescriptorType + 1, 15 other, 0 none
        u32 slot = 7;
        LostBook::Count count = LostBook::NullOther;
        switch (type) {
        case 7: case 9: slot = 0, count = LostBook::NullUniformBuf; break;  // uniform (dynamic)
        case 8: case 10: slot = 1, count = LostBook::NullStorageBuf; break; // storage (dynamic)
        case 2: case 3: case 11: slot = 2, count = LostBook::NullSampled; break;
        case 4: slot = 3, count = LostBook::NullStorageImage; break;
        case 5: slot = 4, count = LostBook::NullUniformTexel; break;
        case 6: slot = 5, count = LostBook::NullStorageTexel; break;
        default: slot = kind == C::HandleAttachment ? 6 : 7; break;
        }
        null_by_kind[slot].fetch_add(1, std::memory_order_relaxed);
        if (replay) null_at_replay.fetch_add(1, std::memory_order_relaxed);
        if (!replay && (slot == 1 || slot == 3 || slot == 5)) LostBook::NoteNullDescriptor(); // FEAT-SGT-079 (free25)
        LostBook::Add(count);
        // The first 8 storage ones at record (a shader may write through them; with nullDescriptor
        // a write to a null descriptor is discarded). At replay the draw is not known.
        if (!replay && (slot == 1 || slot == 3 || slot == 5) &&
            null_storage_logged.fetch_add(1, std::memory_order_relaxed) < 8) {
            static constexpr const char* kType[3] = {"storage buffer", "storage image", "storage texel buffer"};
            LOG_ERROR(Render_Vulkan,
                      "FEAT-SGT-079 free15 null storage descriptor: {} (write index {}) at record: job {}, owner {}, "
                      "last stage program bound on this thread {:#018x}, bind path {}",
                      kType[(slot - 1) / 2], index, ClearedMetaJob(), ThreadOwner(), g_bind_hash,
                      t_handle_path ? t_handle_path : "none named");
        }
    }
    // free14: 64 of each dead book (the first run's 8 were all one buffer's binds).
    const u32 cap = null_allowed ? 4u : dead ? 64u : 8u;
    if (handle_logged[book].fetch_add(1, std::memory_order_relaxed) >= cap) return;
    static constexpr const char* kSite[C::HandleSiteCount] = {
        "descriptor buffer", "descriptor image view", "descriptor texel view", "attachment",
        "buffer copy destination", "fill destination", "clear destination", "resolve destination",
        "vertex buffer", "index buffer", "image copy destination"};
    const int owner = ThreadOwner();
    const u64 job_now = replay ? 0 : ClearedMetaJob();
    const u64 taken_now = MapPipe::JobsTaken();
    const std::string context =
        replay ? fmt::format("at replay on the sequencer (the recording draw's job, owner and stretch are not known "
                             "here; jobs taken now {})", taken_now)
               : fmt::format("at record: job {}, owner {}, level {} (configured {}), {}, bind path {}{}{}", job_now,
                             owner < 0 ? std::string{"none"} : std::to_string(owner),
                             Native::LockTime::FreeLevelOf(job_now), Native::LockTime::FreeConfigured(),
                             Native::LockTime::FreeLock::Unlocked() ? "in the lock-free stretch"
                                                                    : "under `mutex` (or not a free draw)",
                             t_handle_path ? t_handle_path : "none named", t_handle_detail ? ", found by " : "",
                             t_handle_detail ? t_handle_detail : "");
    // FEAT-SGT-079 (free14): who let it go: the rule that took it out (with the job, jobs taken and
    // flight mark there), where it was destroyed (thread, job, jobs taken), and how many jobs were
    // taken between the destroy and this use.
    std::string state = "null";
    if (dead) {
        const auto signed_gap = [](u64 now, u64 then) {
            return now >= then ? fmt::format("{}", now - then) : fmt::format("-{}", then - now);
        };
        const std::string unlink =
            info.rule ? fmt::format("taken out by {} (guest {:#x}..{:#x}) on job {}, jobs taken {}, flight mark {}",
                                    info.rule, info.begin, info.end, info.rule_job, info.rule_taken, info.rule_flight)
                      : std::string{"taken out where no rule is noted"};
        state = fmt::format("destroyed and not made again (retired): {}; destroyed (#{}) at {} on thread {} (owner {}), "
                            "job {}, jobs taken {}; jobs taken since the destroy {}{}",
                            unlink, info.serial, info.site ? info.site : "a site with no label", info.thread,
                            info.owner < 0 ? std::string{"none"} : std::to_string(info.owner), info.job, info.taken,
                            signed_gap(taken_now, info.taken),
                            replay || job_now == 0 || info.rule_job == 0
                                ? std::string{}
                                : fmt::format(", this job {} the unlinking job by {}",
                                              job_now >= info.rule_job ? "after" : "before",
                                              job_now >= info.rule_job ? job_now - info.rule_job
                                                                       : info.rule_job - job_now));
    }
    LOG_ERROR(Render_Vulkan, "FEAT-SGT-079 free13 handle check: {} {} handle {:#x} (index {}) {} | object state: {}",
              null_allowed ? "null (Vulkan allows it here)" : dead ? "DEAD" : "NULL",
              kSite[std::min<u32>(kind, C::HandleSiteCount - 1)], handle, index, context, state);
}

void NativeRenderer::NoteOrder(OrderSite site, u64 key) {
    const u64 job = ClearedMetaJob();
    if (job == 0) return;
    const u64 full = key * 0x9E3779B97F4A7C15ull ^ (u64(site) << 56) ^ u64(site);
    const u32 shard = u32(full >> 60) & 15u;
    std::scoped_lock lock{order_book.mutex[shard]};
    Native::LockTime::LeafHold leaf_hold_1872{Native::LockTime::LeafOrderBook}; // FEAT-SGT-079 (free26)
    u64& last = order_book.last[shard][full];
    if (job < last) {
        order_book.late[site].fetch_add(1, std::memory_order_relaxed);
        if (site == OrderClearPending) LostBook::NoteClearPendingLate(key, job, last); // FEAT-SGT-079 (free15)
        return;
    }
    last = job;
}

void NativeRenderer::SeqClearJob(u64 job) {
    // Under seq_clears.mutex.
    if (job == 0) return;
    if (job < seq_clears.last_job) {
        seq_clears.counts[7].fetch_add(1, std::memory_order_relaxed);
        return;
    }
    seq_clears.last_job = job;
}

void NativeRenderer::SeqClearSet(VAddr address, u64 job) {
    std::scoped_lock lock{seq_clears.mutex};
    SeqClearJob(job);
    seq_clears.pending.insert(address);
    seq_clears.taken_by.erase(address);
}

bool NativeRenderer::SeqClearTake(VAddr address, u64 serial, u64 job) {
    if (address >> 63) {
        // FEAT-SGT-079 (free15; free16: not with SHADGT_RECORDER_B_HUD_CLEAR_HERE=1): a HUD picture (HudClearKey): the first pass begin replayed into it
        // for a newer frame or generation clears it; a pass begun again in the same draw likewise.
        const u64 picture = (address >> 40) & 0x7fffff, gen = address & 0xffffffffffull;
        std::scoped_lock lock{seq_clears.mutex};
        auto [it, fresh] = seq_clears.hud_taken.try_emplace(picture, gen, serial);
        bool clear = fresh;
        if (!fresh) {
            auto& [last_gen, by] = it->second;
            // A newer frame (or a newer generation of the same frame); 32-bit frames wrap after years.
            const bool newer = (gen & 0xffffffff) != (last_gen & 0xffffffff)
                                   ? s32(u32(gen) - u32(last_gen)) > 0
                                   : (gen >> 32) > (last_gen >> 32);
            if (newer) {
                last_gen = gen, by = serial, clear = true;
            } else if (gen == last_gen) {
                clear = by == serial;
            } else {
                seq_clears.hud_counts[2].fetch_add(1, std::memory_order_relaxed);
            }
        }
        seq_clears.hud_counts[clear ? 0 : 1].fetch_add(1, std::memory_order_relaxed);
        if (clear) Vulkan::LostBook::Add(Vulkan::LostBook::ClearSets);
        return clear;
    }
    seq_clears.counts[2].fetch_add(1, std::memory_order_relaxed);
    std::scoped_lock lock{seq_clears.mutex};
    SeqClearJob(job);
    if (const auto by = seq_clears.taken_by.find(address); by != seq_clears.taken_by.end() && by->second == serial) {
        seq_clears.counts[4].fetch_add(1, std::memory_order_relaxed);
        return true; // the same draw's pass, begun again
    }
    if (seq_clears.pending.erase(address) == 0) return false;
    seq_clears.taken_by[address] = serial;
    seq_clears.counts[3].fetch_add(1, std::memory_order_relaxed);
    return true;
}

u64 NativeRenderer::MapSeq() {
    const u64 arrival = Map().seq.fetch_add(1, std::memory_order_relaxed) + 1;
    if (!MapJobKeys()) return arrival;
    const u64 job = t_ctx && !MapPipe::JobItem() ? MapPipe::JobNumber() : 0;
    if (job != 0) {
        if (t_map_key_job != job) t_map_key_job = job, t_map_key_n = 0;
        t_map_key_n = std::min<u64>(t_map_key_n + 1, (u64{1} << MapKeyShift) / MapKeyStep - 1);
        const u64 key = job << MapKeyShift | t_map_key_n * MapKeyStep;
        MapKeyRaise(job, key);
        t_map_key_last_free = key;
        return key;
    }
    // No job. FEAT-SGT-079 (free12, was a global max that ratcheted: one number placed at a high
    // job pinned every later one above it). A recorder (a ring owner) between jobs or in a job
    // item: right after its own last number, in that job's range (its markers on its ring stay
    // rising). Any other thread (no ring): after the lowest running job's highest number so far,
    // or at the next job not taken when none runs. Unique in that job's range (MapKeyIn), never a
    // multiple of the step, so never equal to a job's own number.
    u64 job_at = 0, from = 0;
    if (t_ctx && t_map_key_last_free != 0) {
        job_at = t_map_key_last_free >> MapKeyShift;
        from = t_map_key_last_free;
    } else if (const u64 low = MapPipe::LowestRunningJob(); low != 0) {
        job_at = low;
        from = low << MapKeyShift;
        if (MapPipe::HighestRunningJob() > low) g_map_key_ahead.fetch_add(1, std::memory_order_relaxed);
    } else {
        job_at = MapPipe::JobsTaken() + 1;
        from = job_at << MapKeyShift;
    }
    const u64 key = MapKeyIn(job_at, from);
    if (t_ctx) t_map_key_last_free = key;
    return key;
}

void NativeRenderer::MapEmit(std::shared_ptr<MapEvent> event) {
    if (!t_val.list.empty()) [[unlikely]] ValFlush(); // FEAT-SGT-079 (free3): the answers taken before it go first
    MapBooks& b = Map();
    if (event->seq == 0) event->seq = MapSeq();
    Stream* const s = t_ctx ? &t_ctx->stream : nullptr;
    CommandRing* const ring = s && s->list ? s->cmd.Ring() : nullptr;
    if (IsOwnRing(ring)) {
        MapBooks::Add(b.events_marked);
        const u64 before = ring->Recorded();
        ring->RecordMarker([books = &b, e = std::move(event)](Scheduler&) { books->Run(e); });
        // PERF-SGT-447: a marker is no command; a full barrier right before it is still the last.
        if (s->full_barrier_ring == ring && s->full_barrier_mark == before) {
            s->full_barrier_mark = ring->Recorded();
        }
        return;
    }
    // No owner's ring here (another thread, or no list open): met before the next marker
    // numbered after it.
    if (event->kind == MapEvent::Take) MapBooks::Add(b.takes_no_ring);
    MapBooks::Add(b.events_queued);
    std::scoped_lock lock{b.queue_mutex};
    if (b.queued.size() >= (size_t{1} << 20)) {
        MapBooks::Add(b.queue_dropped);
        return;
    }
    const u64 key = event->seq;
    b.queued.emplace(key, std::move(event));
}

void NativeRenderer::MapPagesSet(MapBook book, std::vector<VAddr>&& pages) {
    if (pages.empty()) return;
    MapBooks& b = Map();
    const MapWriter w = MapBooks::Writer();
    for (const VAddr page : pages) b.Stamp(book, page, w, true);
    MapCountMarks(book, true, pages.size());
    auto e = std::make_shared<MapEvent>();
    e->kind = MapEvent::Set;
    e->book = book;
    e->pages = std::move(pages);
    MapEmit(std::move(e));
}

void NativeRenderer::MapPagesCleared(MapBook book, std::vector<VAddr>&& pages) {
    if (pages.empty()) return;
    MapBooks& b = Map();
    const MapWriter w = MapBooks::Writer();
    for (const VAddr page : pages) b.Stamp(book, page, w, true);
    MapCountMarks(book, false, pages.size());
    auto e = std::make_shared<MapEvent>();
    e->kind = MapEvent::Clear;
    e->book = book;
    e->pages = std::move(pages);
    MapEmit(std::move(e));
}

void NativeRenderer::MapRangeCleared(MapBook book, VAddr begin, VAddr end) {
    if (begin >= end) return;
    MapBooks& b = Map();
    MapBooks::Add(b.range_clears[book]);
    if ((end - begin) / 4096 <= MapStampCap) {
        const MapWriter w = MapBooks::Writer();
        for (VAddr page = begin & ~VAddr{0xfff}; page < end; page += 4096) b.Stamp(book, page, w, true);
    }
    auto e = std::make_shared<MapEvent>();
    e->kind = MapEvent::Range;
    e->book = book;
    e->a = begin;
    e->b = end;
    MapEmit(std::move(e));
}

void NativeRenderer::MapDownloadsSet(std::vector<std::array<VAddr, 3>>&& marks) {
    if (marks.empty()) return;
    MapBooks& b = Map();
    const MapWriter w = MapBooks::Writer();
    for (const auto& mark : marks) b.Stamp(MapDownloads, mark[0], w, true);
    MapCountMarks(MapDownloads, true, marks.size());
    auto e = std::make_shared<MapEvent>();
    e->kind = MapEvent::Downloads;
    e->marks = std::move(marks);
    MapEmit(std::move(e));
}

void NativeRenderer::MapTakeDone(std::unique_ptr<MapTakeNote> note) {
    auto e = std::make_shared<MapEvent>();
    e->kind = MapEvent::Take;
    e->seq = note->decide_seq;
    e->take = std::move(note);
    MapEmit(std::move(e));
}

// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=9, S9): page tickets. The recorder keeps the
// order-free work of a page take (the pages it claims from the live list, the re-arm, the bytes
// read into upload memory, the FIX-173 snapshot and changed runs, the imports planned) and
// leaves a slot where it recorded the copies; the sequencer, meeting the slot in replay order,
// copies the pages its own dirty book has due, by the kind its own books give (TakeReal). Its
// books are the map shadow's, fed by markers in the owners' rings (and events queued by seq).
bool NativeRenderer::S9Here() {
    if (!map_count || !t_ctx || !S9()) {
        return false;
    }
    Stream& s = t_ctx->stream;
    if (&Ctx().stream != &s || !s.list) {
        return false;
    }
    CommandRing* const ring = s.cmd.Ring();
    return IsOwnRing(ring);
}

void NativeRenderer::S9Slot(Stream& s, std::unique_ptr<MapTakeNote> note,
                            std::chrono::steady_clock::time_point start) {
    MapBooks& b = Map();
    const u32 m = note->mirror ? 1 : 0;
    note->real = true;
    note->recorder_ns = MapNs(start);
    MapBooks::Add(b.s9_tickets[m]);
    MapBooks::Add(b.s9_ticket_pages[m], note->pages.size());
    MapBooks::Add(b.s9_ticket_bytes[m], note->bytes_read);
    MapBooks::Add(b.s9_recorder_ns[m], note->recorder_ns);
    auto e = std::make_shared<MapEvent>();
    e->kind = MapEvent::Take;
    e->seq = note->decide_seq;
    e->take = std::move(note);
    MapBooks::Add(b.events_marked);
    // A command, not a marker: the copies are recorded here (the last full barrier stays where
    // it is, so a barrier after the slot is not taken as redundant).
    s.cmd.Run([books = &b, e = std::move(e)](vk::CommandBuffer cmd) { books->Run(e, cmd); });
}

void NativeRenderer::S9Use(bool mirror, VAddr begin, VAddr end) {
    if (begin >= end || !S9Here()) {
        return;
    }
    auto e = std::make_shared<MapEvent>();
    e->kind = MapEvent::Use;
    e->book = mirror ? MapMirrorDirty : MapRegionDirty;
    e->a = begin;
    e->b = end;
    MapEmit(std::move(e));
}

void NativeRenderer::S9Left(bool mirror, u32 /*reason*/) {
    MapBooks::Add(Map().s9_left[mirror ? 1 : 0]);
}

void NativeRenderer::ValNote(u8 kind, VAddr address, u64 size, const void* answer) {
    MapBooks& b = Map();
    static const bool hooked = [] { // the hand-over at each job's end
        AmdGpu::DrawPipe::job_end_hook.store(&NativeRenderer::ValFlush, std::memory_order_relaxed);
        return true;
    }();
    (void)hooked;
    if (!t_ctx || MapPipe::JobItem() || MapPipe::JobNumber() == 0) {
        MapBooks::Add(b.val_outside);
        return;
    }
    if (!map_count || !(kind == 0 ? S10() && region_view : S16())) {
        MapBooks::Add(b.val_no_book[kind]); // the sequencer keeps no book of this kind
        return;
    }
    if (!t_s10_pending.empty() || !t_v1_pending.empty()) {
        MapBooks::Add(b.val_own_pending[kind]); // this thread's own change is not handed over yet
        return;
    }
    Stream& s = t_ctx->stream;
    CommandRing* const ring = s.list && &Ctx().stream == &s ? s.cmd.Ring() : nullptr;
    if (!IsOwnRing(ring)) {
        MapBooks::Add(b.val_no_ring);
        return;
    }
    ValPending& p = t_val;
    const u64 job = MapPipe::JobNumber();
    if (!p.list.empty() && (p.job != job || p.ring != ring || p.serial != s.serial)) {
        MapBooks::Add(b.val_dropped, p.list.size());
        p.list.clear();
    }
    if (p.list.size() >= 4096) {
        MapBooks::Add(b.val_dropped);
        return;
    }
    p.job = job, p.ring = ring, p.serial = s.serial;
    // FEAT-SGT-079 (free4): one record per distinct answer in a job (the first, the lowest seq);
    // the last 64 pending are looked at.
    for (size_t i = p.list.size(), k = 0; i-- > 0 && k < 64; ++k) {
        const ValAnswer& a = p.list[i];
        if (a.address == address && a.size == size && a.answer == answer && a.kind == kind) {
            MapBooks::Add(b.val_repeats);
            return;
        }
    }
    p.list.push_back({address, size, answer, MapSeq(), kind});
    MapBooks::Add(b.val_noted[kind]);
}

void NativeRenderer::ValFlush() {
    ValPending& p = t_val;
    if (p.list.empty()) return;
    MapBooks& b = Map();
    std::vector<ValAnswer> list;
    list.swap(p.list);
    Stream* const s = t_ctx ? &t_ctx->stream : nullptr;
    CommandRing* const ring = s && s->list ? s->cmd.Ring() : nullptr;
    if (!ring || ring != p.ring || s->serial != p.serial || MapPipe::JobNumber() != p.job) {
        MapBooks::Add(b.val_dropped, list.size()); // its list or job ended first
        p.list.swap(list);
        p.list.clear();
        return;
    }
    const auto from = std::chrono::steady_clock::now();
    const u64 start = ring->Recorded();
    for (size_t i = 0; i < list.size(); i += ValBatch::Size) {
        ValBatch batch;
        batch.job = p.job;
        batch.n = u32(std::min<size_t>(ValBatch::Size, list.size() - i));
        for (u32 k = 0; k < batch.n; ++k) batch.a[k] = list[i + k];
        const u64 before = ring->Recorded();
        ring->RecordMarker([books = &b, batch](Scheduler&) { books->ValRun(batch); });
        // PERF-SGT-447: a marker is no command; a full barrier right before it is still the last.
        if (s->full_barrier_ring == ring && s->full_barrier_mark == before) {
            s->full_barrier_mark = ring->Recorded();
        }
        MapBooks::Add(b.val_markers);
    }
    MapBooks::Add(b.val_ring_bytes, ring->Recorded() - start);
    MapBooks::Add(b.val_recorder_ns, MapNs(from));
    list.clear();
    p.list.swap(list); // keeps its capacity
}

void NativeRenderer::ReportValidate() {
    MapBooks& b = Map();
    using B = MapBooks;
    const auto two = [](B::Counter& region, B::Counter& mirror) {
        return fmt::format("{}/{}", B::Take(region), B::Take(mirror));
    };
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-079 validate in 10 s (region/mirror): answers recorded {}; not recorded: outside a "
                "job {}, no owner's ring {}, no sequencer book (view off) {}, own change not handed over "
                "yet {}, the same answer already pending in the job {}; dropped before the hand-over (job or list ended) {}; markers {} ({} KiB of ring); "
                "the sequencer checked {}: the answer would differ {} (must be 0 in turn; out of turn, FREE=2 or 3, a lower job's change the "
                "answer was taken before); not checkable "
                "(a lower job's region intent held) {}; recorder {} us, sequencer {} us",
                two(b.val_noted[0], b.val_noted[1]), B::Take(b.val_outside), B::Take(b.val_no_ring),
                two(b.val_no_book[0], b.val_no_book[1]), two(b.val_own_pending[0], b.val_own_pending[1]),
                B::Take(b.val_repeats), B::Take(b.val_dropped), B::Take(b.val_markers), B::Take(b.val_ring_bytes) >> 10,
                two(b.val_checked[0], b.val_checked[1]), two(b.val_differs[0], b.val_differs[1]),
                B::Take(b.val_held), B::Take(b.val_recorder_ns) / 1000, B::Take(b.val_seq_ns) / 1000);
}

void NativeRenderer::ReportS9() {
    MapBooks& b = Map();
    using B = MapBooks;
    const auto two = [](B::Counter& region, B::Counter& mirror) {
        return fmt::format("{}/{}", B::Take(region), B::Take(mirror));
    };
    const std::string slots = two(b.s9_slots[0], b.s9_slots[1]);
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-079 downstream S9 in 10 s (region/mirror): tickets written {} ({} pages, {} "
                "KiB read, recorder {} us); slots the sequencer ran {}: at the ticket's own slot {}, at an "
                "earlier slot 0 (none: no user slots at this level), later 0 (a slot places only its own "
                "ticket), slots that copied nothing {} (must be 0); pages copied {} ({} KiB); page set "
                "differs (no earlier slot exists at this level, so a skip is a lost copy): ticket pages its "
                "book had not due {} (must be 0; free10: copied all the same {}); region pages decided {}: copy kind differs from the recorder's old choice {} "
                "(must be 0 in turn), the model on the live books differs {} (must be 0), the recorder's "
                "choice used (the ticket lacked the material for the sequencer's) {} (must be 0), runs "
                "the sequencer found {}, pages with downloads copied {}; checks: pages its book had due "
                "but not in the ticket {} (must be 0), users replayed before a page copy they needed "
                "{} of {} checked (must be 0), copied twice {} (must be 0); works still done by a "
                "recorder (no owner's ring) {}; render passes no longer broken 0 (the slot stays "
                "outside the pass); sequencer placing {} us",
                two(b.s9_tickets[0], b.s9_tickets[1]), two(b.s9_ticket_pages[0], b.s9_ticket_pages[1]),
                fmt::format("{}/{}", B::Take(b.s9_ticket_bytes[0]) >> 10, B::Take(b.s9_ticket_bytes[1]) >> 10),
                fmt::format("{}/{}", B::Take(b.s9_recorder_ns[0]) / 1000, B::Take(b.s9_recorder_ns[1]) / 1000),
                slots, slots, two(b.s9_empty[0], b.s9_empty[1]),
                two(b.s9_pages[0], b.s9_pages[1]),
                fmt::format("{}/{}", B::Take(b.s9_bytes[0]) >> 10, B::Take(b.s9_bytes[1]) >> 10),
                two(b.s9_skipped[0], b.s9_skipped[1]), two(b.s9_kept[0], b.s9_kept[1]), B::Take(b.s9_kind_pages), B::Take(b.s9_kind_differs),
                B::Take(b.s9_model_differs), B::Take(b.s9_fallback), B::Take(b.s9_runs_here),
                B::Take(b.s9_download_pages), two(b.s9_missing[0], b.s9_missing[1]),
                two(b.s9_use_early[0], b.s9_use_early[1]), two(b.s9_uses[0], b.s9_uses[1]),
                two(b.s9_twice[0], b.s9_twice[1]), two(b.s9_left[0], b.s9_left[1]), B::Take(b.s9_ns) / 1000);
}

void NativeRenderer::MapReadStructureSlow(VAddr begin, VAddr end) {
    MapBooks& b = Map();
    if (t_map_pic != MapPicNone) b.PicRead();
    if (const MapReader* r = b.Reader()) b.ReadStructure(*r, begin, end, t_map_use);
    if (S10()) S10Read(begin, end); // FEAT-SGT-079 (S10)
}

// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=10, S10): region map intents. Every change of
// `regions` (a make, grow or merge in MakeRegion, a drop by an unmap or a per-frame drop) is
// found where the live index is rebuilt after it, as the extents it took out and put in, and
// published as an intent stamped with the job that made it: into a shared log at once, and to
// the sequencer as a marker in the owner's ring (queued by seq from a thread with no ring). The
// sequencer applies the intents in replay order (job order) to its own map and publishes it as
// a snapshot. A recorder at job k sees snapshot + the logged intents of jobs up to k (and those
// with no job): each map read compares that view with the live map, which stays the one used
// while the turns are on (the view and the live map must agree; nothing reads the view yet).
// The fallback: an intent that takes out an extent a higher job put in (a lower job's make
// merging another owner's make: under overlap only) is counted on the recorder, where the make
// already runs with the other recorders at rest (TurnStop site 0), and the sequencer holds it,
// with every later intent of its job (a merge is two: old extents out, the new one in), until
// the intent that put the extent in is applied. Never met while the turns are on. The view holds
// extents only (no buffers): nothing reads it yet, and mirrors are not in it. Addresses and
// counts only.
void NativeRenderer::S10Rebuilt() {
    const auto from = std::chrono::steady_clock::now();
    MapBooks& b = Map();
    std::vector<std::pair<VAddr, VAddr>> now;
    now.reserve(region_begins.size());
    for (size_t i = 0; i < region_begins.size(); ++i) now.emplace_back(region_begins[i], region_ends[i]);
    auto in = std::make_shared<S10Intent>();
    std::ranges::set_difference(b.s10_known, now, std::back_inserter(in->removed));
    std::ranges::set_difference(now, b.s10_known, std::back_inserter(in->added));
    if (in->removed.empty() && in->added.empty()) {
        return;
    }
    const MapWriter w = MapBooks::Writer();
    in->job = w.job;
    in->seq = MapSeq();
    const bool s11 = S11();
    if (s11) { // FEAT-SGT-079 (S11): each extent put in, with its Region from the live index
        in->s11 = true;
        b.s11_started.store(true, std::memory_order_relaxed);
        in->added_ptrs.reserve(in->added.size());
        if (S14()) { // FEAT-SGT-079 (S14): the take-ins since the last intent (a make's, if any)
            in->taken_in = regions_taken_in - b.s14_last_taken;
            b.s14_last_taken = regions_taken_in;
            b.s14_started.store(true, std::memory_order_relaxed);
        }
        for (const auto& extent : in->added) {
            const auto at = std::ranges::lower_bound(region_begins, extent.first) - region_begins.begin();
            in->added_ptrs.push_back(size_t(at) < region_ptrs.size() ? region_ptrs[size_t(at)] : nullptr);
        }
    }
    for (const auto& extent : in->removed) {
        const auto made = b.s10_made_by.find(extent.first);
        if (in->job != 0 && made != b.s10_made_by.end() && made->second > in->job) {
            MapBooks::Add(b.s10_fallback); // a higher job made it: the sequencer holds this one
            // FEAT-SGT-079 (free10): at FREE=2 or 3 (a test) the first few, a line each: a
            // lower job's map change after a higher job's, in arrival order.
            static std::atomic<u32> logged{};
            if (Native::LockTime::FreeConfigured() >= 2 && logged.fetch_add(1, std::memory_order_relaxed) < 8) {
                LOG_WARNING(Render_Vulkan,
                            "FEAT-SGT-079 free10: job {} (owner {}) took out the extent {:#x}-{:#x} that "
                            "the higher job {} made: a region map change in arrival order",
                            in->job, ThreadOwner(), extent.first, extent.second, made->second);
            }
        }
        if (made != b.s10_made_by.end()) b.s10_made_by.erase(made);
    }
    for (const auto& extent : in->added) b.s10_made_by[extent.first] = in->job;
    b.s10_known = now;
    MapBooks::Add(b.s10_published[in->job != 0 ? 0 : 1]);
    MapBooks::Add(b.s10_removed, in->removed.size());
    MapBooks::Add(b.s10_added, in->added.size());
    {
        std::scoped_lock lock{b.s10_mutex};
        if (b.s10_log.size() >= (size_t{1} << 16)) {
            MapBooks::Add(b.s10_log_over);
            b.s11_poisoned.store(true, std::memory_order_relaxed); // FEAT-SGT-079 (S11)
        } else {
            b.s10_log.emplace(in->seq, in);
        }
        b.s10_version.fetch_add(1, std::memory_order_release);
    }
    // FEAT-SGT-079 (S12): the regions it took out are tied to it (S12Retire).
    if (s11 && !in->removed.empty() && S12()) t_s12_last = {in->seq, in->job};
    // Handed to the sequencer once buffer_map_mutex is released (S10Emit: a ring may wait for
    // room); the view below (rebuilt, so compared whole with the live map) sees it in the log.
    t_s10_pending.push_back(std::move(in));
    MapBooks::Add(b.s10_recorder_ns, MapNs(from));
    if (s11) { // FEAT-SGT-079 (S11): this thread's view, rebuilt now and compared whole
        S11Build(t_ctx && !MapPipe::JobItem() ? MapPipe::JobNumber() : 0);
        return;
    }
    t_s10_view.version = ~u64{0};
    S10Read(0, 0);
}

void NativeRenderer::S10Emit() {
    if (mirror_view) V1Emit(); // FEAT-SGT-079 (S16): mirror intents published under the same lock
    if (t_s10_pending.empty()) {
        return;
    }
    auto pending = std::move(t_s10_pending);
    t_s10_pending.clear();
    Stream* const s = t_ctx ? &t_ctx->stream : nullptr;
    CommandRing* const ring = s && s->list ? s->cmd.Ring() : nullptr;
    const bool in_ring = IsOwnRing(ring); // as MapEmit decides
    for (auto& in : pending) {
        in->in_ring = in_ring; // (read by the sequencer only, after the marker is published)
        auto e = std::make_shared<MapEvent>();
        e->kind = MapEvent::Structure;
        e->seq = in->seq;
        e->intent = std::move(in);
        MapEmit(std::move(e));
    }
}

void NativeRenderer::S10Read(VAddr begin, VAddr end) {
    if (region_view) {
        return; // FEAT-SGT-079 (S11): RegionOver reads the view and checks it (S11Over)
    }
    // FEAT-SGT-079 (free7): its checks read the live index: in a draw without `mutex`, under the map
    // lock (taken before the view's own locks, as the index's writers take them).
    std::shared_lock<Native::LockTime::LeafSharedMutex> check_lock{buffer_map_mutex, std::defer_lock};
    if (Native::LockTime::FreeCheckNeedsMap()) check_lock.lock();
    const auto from = std::chrono::steady_clock::now();
    MapBooks& b = Map();
    const bool in_job = t_ctx && !MapPipe::JobItem();
    const u64 job = in_job ? MapPipe::JobNumber() : 0; // 0: sees every intent
    S10View& v = t_s10_view;
    S10Map uncached;
    const S10Map* view = &v.map;
    if (v.version != b.s10_version.load(std::memory_order_acquire) || (job != 0 && job < v.max_job)) {
        std::shared_ptr<const S10Map> snapshot;
        std::vector<std::shared_ptr<const S10Intent>> log;
        u64 version = 0;
        {
            std::scoped_lock lock{b.s10_mutex};
            snapshot = b.s10_snapshot;
            version = b.s10_version.load(std::memory_order_relaxed);
            log.reserve(b.s10_log.size());
            for (const auto& [seq, in] : b.s10_log) log.push_back(in);
        }
        S10Map map = *snapshot;
        u64 max_job = 0;
        bool all = true;
        for (const auto& in : log) { // by seq: in turn, job order
            max_job = std::max(max_job, in->job);
            if (job != 0 && in->job != 0 && in->job > job) {
                all = false; // a higher job's: not seen from here
                continue;
            }
            for (const auto& [lo, hi] : in->removed) S10Remove(map, lo, hi);
            for (const auto& [lo, hi] : in->added) S10Add(map, lo, hi);
        }
        if (all) {
            v.version = version;
            v.max_job = max_job;
            v.map = std::move(map);
            // A view rebuilt after a change: compared whole with the live map, so every lookup
            // until the next change (RegionOver included, not only these reads) is covered.
            MapBooks::Add(b.s10_wholes);
            Native::LockTime::NoteFreeRead(Native::LockTime::FreeViewCheck); // FEAT-SGT-079 (free3): a check (check-only class)
            bool same = v.map.size() == region_begins.size();
            size_t i = 0;
            for (auto it = v.map.begin(); same && it != v.map.end(); ++it, ++i) {
                same = it->first == region_begins[i] && it->second == region_ends[i];
            }
            if (!same) MapBooks::Add(b.s10_whole_differs);
        } else {
            MapBooks::Add(b.s10_filtered); // a higher job's intent left out (in turn: must be 0)
            uncached = std::move(map);
            view = &uncached;
        }
    }
    if (begin < end) {
        // The live extents over the range, from the index the lookups use.
        std::vector<std::pair<VAddr, VAddr>> live;
        Native::LockTime::NoteFreeRead(Native::LockTime::FreeViewCheck); // FEAT-SGT-079 (free3): a check (check-only class)
        size_t i = size_t(std::upper_bound(region_ends.begin(), region_ends.end(), begin) -
                          region_ends.begin());
        for (; i < region_begins.size() && region_begins[i] < end; ++i) {
            live.emplace_back(region_begins[i], region_ends[i]);
        }
        MapBooks::Add(b.s10_reads);
        if (S10Over(*view, begin, end) != live) {
            static std::atomic<u32> logged{};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 8) { // the first few, a line each
                LOG_WARNING(Render_Vulkan,
                            "FEAT-SGT-079 S10: the view from the sequencer's snapshot and the "
                            "intents up to job {} differs from the live map over {:#x}-{:#x}",
                            job, begin, end);
            }
            MapBooks::Add(b.s10_read_differs);
        }
    }
    MapBooks::Add(b.s10_recorder_ns, MapNs(from));
}

void NativeRenderer::ReportS10() {
    MapBooks& b = Map();
    using B = MapBooks;
    size_t log_now = 0, map_now = 0;
    const u64 held_now = b.s10_held_now.load(std::memory_order_relaxed);
    {
        std::scoped_lock lock{b.s10_mutex};
        log_now = b.s10_log.size();
        map_now = b.s10_snapshot->size();
    }
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-079 downstream S10 in 10 s (region map intents; the live map stays the one "
                "used): intents published {} in a job, {} with no job ({} extents taken out, {} put "
                "in); applied by the sequencer {}: out of job order {} (must be 0), not matching its "
                "map {} (must be 0), held for an extent a later intent makes {} (must be 0 in turn); "
                "fallback taken (a lower job changed an extent a higher job made) {} (must be 0 in "
                "turn); recorder views: reads compared {}, view differs from the live map {} (must "
                "be 0), views rebuilt after a change and compared whole with the live map {}, "
                "differs {} (must be 0), views that left out a higher job's intent {} (must be 0 "
                "in turn); log over its cap {} (must be 0); now: intents not yet applied {}, held "
                "{}, the sequencer's map {} regions; recorders {} us, sequencer {} us",
                B::Take(b.s10_published[0]), B::Take(b.s10_published[1]), B::Take(b.s10_removed),
                B::Take(b.s10_added), B::Take(b.s10_applied), B::Take(b.s10_out_of_order),
                B::Take(b.s10_mismatch), B::Take(b.s10_held_count), B::Take(b.s10_fallback),
                B::Take(b.s10_reads), B::Take(b.s10_read_differs), B::Take(b.s10_wholes),
                B::Take(b.s10_whole_differs), B::Take(b.s10_filtered), B::Take(b.s10_log_over), log_now, held_now, map_now,
                B::Take(b.s10_recorder_ns) / 1000, B::Take(b.s10_ns) / 1000);
}

// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=11, S11): RegionOver on a recorder thread in a job
// answers from that thread's view: the sequencer's snapshot (extents and the Region of each) plus
// the logged intents of jobs up to its own (and those with no job), as flat sorted arrays. Other
// threads, and the other region readers (FirstRegion walks, regions.find, whole-map walks, the
// writers), still read the live map. In turn the view and the live index agree: each rebuilt view
// is compared whole with it (extents and Regions), and one lookup in 64 (every one with
// SHADGT_RECORDER_B_VIEW_CHECK=1) is checked against it. A view never hands out the Region of an
// extent the live map took out: one that a left-out (higher job's) intent took out is answered
// from the live index (counted), so regions are still freed where they are taken out, as before.
bool NativeRenderer::S11Over(VAddr address, u64 size, Region*& found) {
    S11View& v = t_s11_view;
    if (!t_ctx || MapPipe::JobItem() || MapPipe::JobNumber() == 0) {
        if ((++v.outside & (S11Sample - 1)) == 0) Map().S11Flush(v);
        return false;
    }
    const u64 job = MapPipe::JobNumber();
    MapBooks& b = Map();
    if (v.version != b.s10_version.load(std::memory_order_acquire) ||
        (v.filtered ? job != v.job : job < v.max_job)) {
        S11Build(job);
    }
    if (v.off) {
        if ((++v.off_lookups & (S11Sample - 1)) == 0) b.S11Flush(v);
        return false;
    }
    const size_t i = size_t(std::upper_bound(v.begins.begin(), v.begins.end(), address) - v.begins.begin());
    size_t at = v.begins.size();
    if (i != 0 && address < v.ends[i - 1]) {
        at = i - 1;
    } else if (i != v.begins.size() && v.begins[i] < address + size) {
        at = i;
    }
    void* const hit = at != v.begins.size() ? v.ptrs[at] : nullptr;
    const bool sample = (++v.lookups & (S11Sample - 1)) == 0;
    if (at != v.begins.size() && !hit) {
        ++v.stale; // taken out by an intent this view left out: the live index answers
        if (sample) b.S11Flush(v);
        return false;
    }
    if (v.filtered) {
        ++v.filtered_lookups;
        // FEAT-SGT-079 (S14): "none" over a region a higher job put in: kept (in job order it did
        // not exist yet), counted.
        if (!hit && std::ranges::any_of(v.unseen_added, [&](const auto& e) {
                return e.first < address + size && e.second > address;
            })) {
            ++v.missed;
        }
    }
    // FEAT-SGT-079 (S12): a view that keeps a lower job's region differs from the live index by
    // design (counted as filtered lookups); not checked against it.
    if ((sample || S11FullCheck()) && !v.keeps) {
        ++v.checks;
        Native::LockTime::NoteFreeRead(Native::LockTime::FreeViewCheck); // FEAT-SGT-079 (free3): a check (check-only class)
        std::shared_lock<Native::LockTime::LeafSharedMutex> check_lock{buffer_map_mutex, std::defer_lock};
        if (Native::LockTime::FreeCheckNeedsMap()) check_lock.lock(); // FEAT-SGT-079 (free7): the live index
        const size_t j = size_t(std::upper_bound(region_begins.begin(), region_begins.end(), address) -
                                region_begins.begin());
        Region* live = nullptr;
        if (j != 0 && address < region_ends[j - 1]) {
            live = region_ptrs[j - 1];
        } else if (j != region_begins.size() && region_begins[j] < address + size) {
            live = region_ptrs[j];
        }
        if (live != hit) {
            ++v.differs;
            v.off = true; // the live index answers until the next rebuild
            static std::atomic<u32> logged{};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 8) { // the first few, a line each
                LOG_WARNING(Render_Vulkan,
                            "FEAT-SGT-079 S11: job {}'s view answers a lookup at {:#x}+{:#x} with a "
                            "different region than the live index",
                            job, address, size);
            }
        }
        if (sample) b.S11Flush(v);
    } else if (sample) {
        b.S11Flush(v);
    }
    found = static_cast<Region*>(hit);
    return true;
}

// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=13, S13): the other region readers on a recorder in
// a job (walks over a range: RegionsFrom; finds by start: RegionAt) read the view RegionOver reads, so one job sees one map: a region its view keeps
// (S12) from every reader, never the successor from one and the kept region from another. Each
// walk takes a copy of its Regions (a body may rebuild the view). One read in 64 of each kind
// (every one with SHADGT_RECORDER_B_VIEW_CHECK=1) is compared with the live map (must be 0; a
// difference turns the view off until its next rebuild); a view that left out a higher job's
// intent differs by design and is not compared. Outside a job, and with the view off, the live map.
bool NativeRenderer::S13Over(VAddr begin, VAddr end, u8 kind, RegionList& out) {
    S13Thread& t = t_s13;
    const auto count = [&](S13Count c) {
        ++t.n[kind][c];
        if ((++t.events[kind] & (S11Sample - 1)) == 0) Map().S13Flush(t);
    };
    if (!t_ctx || MapPipe::JobItem() || MapPipe::JobNumber() == 0) {
        count(S13Outside);
        return false;
    }
    const u64 job = MapPipe::JobNumber();
    S11View& v = t_s11_view;
    MapBooks& b = Map();
    if (v.version != b.s10_version.load(std::memory_order_acquire) ||
        (v.filtered ? job != v.job : job < v.max_job)) {
        S11Build(job);
    }
    if (v.off) {
        count(S13Off);
        return false;
    }
    size_t i = size_t(std::upper_bound(v.begins.begin(), v.begins.end(), begin) - v.begins.begin());
    if (i != 0 && v.ends[i - 1] > begin) --i;
    out.clear();
    for (; i < v.begins.size() && v.begins[i] < end; ++i) {
        if (!v.ptrs[i]) { // no usable region: the live map answers the whole read
            out.clear();
            count(S13Stale);
            return false;
        }
        out.push_back(static_cast<Region*>(v.ptrs[i]));
    }
    if (v.filtered && std::ranges::any_of(v.unseen_added, [&](const auto& e) { // FEAT-SGT-079 (S14)
            return e.first < end && e.second > begin &&
                   std::ranges::none_of(out, [&](const Region* r) { return r->begin < e.second && r->end > e.first; });
        })) {
        ++v.missed;
    }
    // Any filtered view (a higher job's intent left out) may differ from the live map by design.
    const bool sample = ((t.events[kind] + 1) & (S11Sample - 1)) == 0;
    if ((sample || S11FullCheck()) && !v.filtered) {
        ++t.n[kind][S13Checks];
        Native::LockTime::NoteFreeRead(Native::LockTime::FreeViewCheck); // FEAT-SGT-079 (free3): a check (check-only class)
        std::shared_lock<Native::LockTime::LeafSharedMutex> check_lock{buffer_map_mutex, std::defer_lock};
        if (Native::LockTime::FreeCheckNeedsMap()) check_lock.lock(); // FEAT-SGT-079 (free7): the live map
        auto it = regions.upper_bound(begin);
        if (it != regions.begin() && std::prev(it)->second.end > begin) --it;
        size_t k = 0;
        bool same = true;
        for (; same && it != regions.end() && it->second.begin < end; ++it, ++k) {
            same = k < out.size() && out[k] == &it->second;
        }
        if (!same || k != out.size()) {
            ++t.n[kind][S13Differs];
            v.off = true; // the live map answers until the next rebuild
            static std::atomic<u32> logged{};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 8) { // the first few, a line each
                LOG_WARNING(Render_Vulkan,
                            "FEAT-SGT-079 S13: job {}'s view answers a read ({}) over {:#x}-{:#x} "
                            "with other regions than the live map",
                            job, kind, begin, end);
            }
        }
    }
    count(S13Moved);
    return true;
}

void NativeRenderer::ReportS13() {
    MapBooks& b = Map();
    b.S13Flush(t_s13);
    std::string kinds;
    static constexpr std::array<const char*, 2> names{"walks over a range", "finds by start"};
    for (size_t k = 0; k < names.size(); ++k) {
        auto& c = b.s13[k];
        kinds += fmt::format("{}{}: from the view {}, outside a job {}, view off {}, no usable region {} "
                             "(must be 0 in turn), checked {}, differs {} (must be 0)",
                             k ? "; " : "", names[k], MapBooks::Take(c[S13Moved]),
                             MapBooks::Take(c[S13Outside]), MapBooks::Take(c[S13Off]),
                             MapBooks::Take(c[S13Stale]), MapBooks::Take(c[S13Checks]),
                             MapBooks::Take(c[S13Differs]));
    }
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-079 downstream S13 in 10 s (the other region readers on a recorder in a job "
                "read its view{}; counts added every 64): {}",
                S11FullCheck() ? ", every read checked" : ", one in 64 checked", kinds);
}

// FEAT-SGT-079 (S14): the take-in count a recorder in a job checks its write-back plans against:
// the applied total, with the intents its view holds (its own job's and lower ones'), so a higher
// job's make does not change it (RegionPlanValid would refuse, or the plan made again). It is
// counted even with the view off (its extents differ from the live map): a plan stamped from it
// is checked against it in the same job. regions_taken_in outside a job, or when the log lost an
// intent. In turn the two are equal (checked with every whole view).
u64 NativeRenderer::S14TakenIn() {
    if (!t_ctx || MapPipe::JobItem() || MapPipe::JobNumber() == 0) {
        return regions_taken_in;
    }
    const u64 job = MapPipe::JobNumber();
    S11View& v = t_s11_view;
    MapBooks& b = Map();
    if (v.version != b.s10_version.load(std::memory_order_acquire) ||
        (v.filtered ? job != v.job : job < v.max_job)) {
        S11Build(job);
    }
    // Before the first counted intent the count has no base yet (take-ins before it are in it).
    if (!S11() || b.s11_poisoned.load(std::memory_order_relaxed) ||
        !b.s14_started.load(std::memory_order_relaxed)) {
        return regions_taken_in;
    }
    if ((++v.taken_reads & (S11Sample - 1)) == 0) MapBooks::Add(b.s14_taken_reads, S11Sample);
    return v.taken_in;
}

// FEAT-SGT-079 (S14): a writer's plan from the view. The live map is still the one changed (the
// regions a make takes in and a drop takes out are its nodes): the plan from the view is made
// beside the live one and compared (in turn: the same). Only a whole view (no higher job's intent
// left out) can be compared; a filtered one is counted.
bool NativeRenderer::S14ViewExtents(S14Extents& out, u8 writer) {
    MapBooks& b = Map();
    if (!t_ctx || MapPipe::JobItem() || MapPipe::JobNumber() == 0) {
        MapBooks::Add(b.s14_skips[0]);
        return false;
    }
    const u64 job = MapPipe::JobNumber();
    S11View& v = t_s11_view;
    if (v.version != b.s10_version.load(std::memory_order_acquire) ||
        (v.filtered ? job != v.job : job < v.max_job)) {
        S11Build(job);
    }
    if (v.off || v.filtered) {
        MapBooks::Add(b.s14_skips[v.off ? 1 : 2]);
        return false;
    }
    // One in 4 of each writer's plans made twice (each per-frame scan: at most 32 a session).
    static std::array<std::atomic<u32>, S14Writers> turns{};
    if (!S11FullCheck() && writer != S14PerFrame &&
        (turns[writer].fetch_add(1, std::memory_order_relaxed) & 3) != 0) {
        MapBooks::Add(b.s14_skips[3]);
        return false;
    }
    out.clear();
    out.reserve(v.begins.size());
    for (size_t i = 0; i < v.begins.size(); ++i) out.push_back({v.begins[i], {v.begins[i], v.ends[i], v.ptrs[i]}});
    MapBooks::Add(b.s14_plans[writer]);
    return true;
}

void NativeRenderer::S14Planned(u8 writer, bool same, VAddr begin, VAddr end, u64 ns) {
    MapBooks& b = Map();
    MapBooks::Add(b.s14_ns, ns);
    if (same) return;
    MapBooks::Add(b.s14_plan_differs[writer]);
    static std::atomic<u32> logged{};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 8) { // the first few, a line each
        LOG_WARNING(Render_Vulkan,
                    "FEAT-SGT-079 S14: job {}'s plan from the view ({}) over {:#x}-{:#x} differs from "
                    "the live map's",
                    MapPipe::JobNumber(), writer, begin, end);
    }
}

// FEAT-SGT-079 (S14): CPU writes are not in job order, so a write is filed into every region it
// can reach: the live ones (SortRegionWrites) and the kept ones (a region taken out that a lower
// job's view may still read; in turn none reads it, and it gets the pages it would have had).
// Under write_books_mutex, then s12_mutex (the sweep cannot free one meanwhile).
u64 NativeRenderer::S14FileKept(VAddr begin, VAddr end) {
    MapBooks& b = Map();
    if (b.s12_kept_count.load(std::memory_order_relaxed) == 0) {
        return 0;
    }
    const auto from = std::chrono::steady_clock::now();
    u64 pages = 0;
    {
        std::scoped_lock lock{b.s12_mutex};
        for (auto& [seq, kept] : b.s12_kept) {
            for (auto& node : kept.nodes) {
                Region& region = node.mapped();
                if (!(region.begin < end && region.end > begin)) continue;
                for (VAddr page = std::max(begin, region.begin); page < std::min(end, region.end);
                     page += 4096) {
                    region.dirty_pages.push_back(page);
                    ++pages;
                }
                region.dirty_sorted = false;
                region.dirty_any.Set(!region.dirty_pages.empty());
            }
        }
    }
    if (pages) MapBooks::Add(b.s14_kept_pages, pages);
    MapBooks::Add(b.s14_file_ns, MapNs(from));
    return pages;
}

void NativeRenderer::S14NoRegion(u64 writes) {
    MapBooks::Add(Map().s14_no_region, writes);
}

void NativeRenderer::ReportS14() {
    MapBooks& b = Map();
    using B = MapBooks;
    b.S11Flush(t_s11_view);
    static constexpr std::array<const char*, 3> names{"makes", "drops", "per-frame scans"};
    std::string writers;
    for (size_t w = 0; w < names.size(); ++w) {
        writers += fmt::format("{}{} planned from the view {}, differs {}", w ? "; " : "", names[w],
                               B::Take(b.s14_plans[w]), B::Take(b.s14_plan_differs[w]));
    }
    LOG_INFO(Render_Vulkan,
             "FEAT-SGT-079 downstream S14 in 10 s (writers' plans from the view{}): {} (differs must "
             "be 0); not planned from it: outside a job {}, view off {}, view filtered {} (0 in "
             "turn), not sampled {}; take-in counts from the view {} (counted every 64), checked "
             "with a whole view {}, differs {} (must be 0); reads answered none over a higher job's "
             "region {} (0 in turn); CPU-written pages filed into kept regions {}, writes over no "
             "region live or kept {}; recorder planning {} us, write filing {} us, sequencer 0 "
             "(one add per intent applied)",
             S11FullCheck() ? ", every plan" : ", one make and drop in 4, every per-frame scan", writers, B::Take(b.s14_skips[0]),
             B::Take(b.s14_skips[1]), B::Take(b.s14_skips[2]), B::Take(b.s14_skips[3]),
             B::Take(b.s14_taken_reads), B::Take(b.s14_taken_checks), B::Take(b.s14_taken_differs),
             B::Take(b.s14_missed), B::Take(b.s14_kept_pages), B::Take(b.s14_no_region),
             B::Take(b.s14_ns) / 1000, B::Take(b.s14_file_ns) / 1000);
}

// FEAT-SGT-079 (S15): each writer kind counted where it runs: a recorder in a job, a recorder
// outside one, the mapping thread (unmap), any other thread (the sequencer has no writer).
bool NativeRenderer::S15Start(u8 kind, S14Extents* out, bool write) {
    S15Note(kind, S15Called);
    const bool in_job = t_ctx && !MapPipe::JobItem() && MapPipe::JobNumber() != 0;
    S15Note(kind, in_job ? S15InJob
                 : t_ctx ? S15RecorderNoJob
                 : t_version_source == VersionSource::Mapping ? S15Mapping
                                                              : S15Other);
    if (!out || !in_job) {
        return false;
    }
    const u64 job = MapPipe::JobNumber();
    S11View& v = t_s11_view;
    MapBooks& b = Map();
    if (v.version != b.s10_version.load(std::memory_order_acquire) ||
        (v.filtered ? job != v.job : job < v.max_job)) {
        S11Build(job);
    }
    if (v.off || v.filtered) {
        // A filtered view's plan names regions the live map no longer holds: today's plan.
        S15Note(kind, v.off ? S15ViewOff : S15Filtered);
        // FEAT-SGT-079 (free12): a filtered make is done on the live map in arrival order (S10's
        // fall-back when it takes in a higher job's region); those for a write counted apart.
        if (!v.off && write) MapBooks::Add(b.s15_filtered_writes);
        return false;
    }
    out->clear();
    out->reserve(v.begins.size());
    for (size_t i = 0; i < v.begins.size(); ++i) {
        out->push_back({v.begins[i], {v.begins[i], v.ends[i], v.ptrs[i]}});
    }
    return true;
}

void NativeRenderer::S15Note(u8 kind, u8 count, u64 n) {
    MapBooks::Add(Map().s15[kind][count], n);
}

void NativeRenderer::S15Ns(u64 ns) {
    MapBooks::Add(Map().s15_ns, ns);
}

bool NativeRenderer::S15Sample() {
    static std::atomic<u32> turns{};
    return S11FullCheck() || (turns.fetch_add(1, std::memory_order_relaxed) & 3) == 0;
}

bool NativeRenderer::S15PlanRefused(const WritebackPlan& plan) {
    if (!t_ctx || MapPipe::JobItem() || MapPipe::JobNumber() == 0 || RegionPlanValid(plan)) {
        return false;
    }
    MapBooks::Add(Map().s15_plans_refused); // must be 0 in turn
    static std::atomic<u32> logged{};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 8) {
        LOG_WARNING(Render_Vulkan,
                    "FEAT-SGT-079 S15: job {}'s write-back plan names a region that changed; the "
                    "work is skipped",
                    MapPipe::JobNumber());
    }
    return true;
}

void NativeRenderer::ReportS15() {
    MapBooks& b = Map();
    using B = MapBooks;
    static constexpr std::array<const char*, S15Kinds> names{"makes", "drops (unmap and other)",
                                                             "drops by the per-frame scan",
                                                             "per-frame scans"};
    std::string kinds;
    for (size_t k = 0; k < S15Kinds; ++k) {
        auto& c = b.s15[k];
        kinds += fmt::format("{}{}: called {}, recorder in a job {}, recorder outside a job {}, "
                             "mapping thread {}, other thread {}",
                             k ? "; " : "", names[k], B::Take(c[S15Called]), B::Take(c[S15InJob]),
                             B::Take(c[S15RecorderNoJob]), B::Take(c[S15Mapping]), B::Take(c[S15Other]));
        if (k == S15Make) {
            kinds += fmt::format(", view off {}, filtered {} (0 in turn), done from the view {}, "
                                 "check failed (live plan done) {} (must be 0 in turn), refused by "
                                 "the view's plan {}, no buffer {}, compared with the live plan {}, "
                                 "differs {} (must be 0)",
                                 B::Take(c[S15ViewOff]), B::Take(c[S15Filtered]), B::Take(c[S15Executed]),
                                 B::Take(c[S15CheckFailed]), B::Take(c[S15Refused]),
                                 B::Take(c[S15NoBuffer]), B::Take(c[S15Compared]), B::Take(c[S15Differs]));
        }
        if (k == S15Scan) {
            kinds += fmt::format(" (counted once due), refused by the limit {}, nothing inside {}",
                                 B::Take(c[S15Limit]), B::Take(c[S15Nothing]));
        }
    }
    LOG_INFO(Render_Vulkan,
             "FEAT-SGT-079 downstream S15 in 10 s (makes in a job carry out the plan from the view"
             "{}): {}; write-back plans refused in a job {} (must be 0 in turn); free12: filtered makes "
             "for a write {} (the filtered ones are done on the live map in arrival order); recorder {} us, "
             "sequencer 0",
             S11FullCheck() ? ", every one compared" : ", one in 4 compared", kinds,
             B::Take(b.s15_plans_refused), B::Take(b.s15_filtered_writes), B::Take(b.s15_ns) / 1000);
}

void NativeRenderer::S11Build(u64 job) {
    const auto from = std::chrono::steady_clock::now();
    MapBooks& b = Map();
    S11View& v = t_s11_view;
    b.S11Flush(v);
    if (!S11()) {
        v.off = true;
        v.version = b.s10_version.load(std::memory_order_acquire);
        return;
    }
    std::shared_ptr<const S10Map> snapshot;
    std::shared_ptr<const S11Ptrs> ptr_snapshot;
    std::vector<std::shared_ptr<const S10Intent>> log;
    u64 version = 0, taken_in = 0;
    {
        std::scoped_lock lock{b.s10_mutex};
        snapshot = b.s10_snapshot;
        ptr_snapshot = b.s11_ptr_snapshot;
        taken_in = b.s14_taken_snapshot; // FEAT-SGT-079 (S14)
        version = b.s10_version.load(std::memory_order_relaxed);
        log.reserve(b.s10_log.size());
        for (const auto& [seq, in] : b.s10_log) log.push_back(in);
    }
    S10Map map = *snapshot;
    S11Ptrs ptrs = *ptr_snapshot;
    std::vector<std::pair<VAddr, VAddr>> unseen; // extents a left-out intent took out
    v.unseen_added.clear(); // FEAT-SGT-079 (S14)
    u64 max_job = 0;
    bool all = true;
    for (const auto& in : log) { // by seq: in turn, job order
        max_job = std::max(max_job, in->job);
        if (job != 0 && in->job != 0 && in->job > job) {
            all = false; // a higher job's: not seen from here
            unseen.insert(unseen.end(), in->removed.begin(), in->removed.end());
            if (region_writers) v.unseen_added.insert(v.unseen_added.end(), in->added.begin(), in->added.end()); // (S14)
            continue;
        }
        taken_in += in->taken_in; // FEAT-SGT-079 (S14)
        for (const auto& [lo, hi] : in->removed) {
            S10Remove(map, lo, hi);
            ptrs.erase(lo);
        }
        for (size_t i = 0; i < in->added.size(); ++i) {
            S10Add(map, in->added[i].first, in->added[i].second);
            ptrs[in->added[i].first] = i < in->added_ptrs.size() ? in->added_ptrs[i] : nullptr;
        }
    }
    v.begins.clear();
    v.ends.clear();
    v.ptrs.clear();
    v.begins.reserve(map.size());
    v.ends.reserve(map.size());
    v.ptrs.reserve(map.size());
    u64 no_ptr = 0;
    // FEAT-SGT-079 (S12): an extent a left-out intent took out keeps its region while that is
    // kept (its intent applied and the jobs below recorded frees it, this job among them).
    const bool keeps = !unseen.empty() && S12();
    std::unique_lock<std::mutex> kept_lock;
    if (keeps) kept_lock = std::unique_lock{b.s12_mutex};
    std::vector<void*> not_kept; // FEAT-SGT-079 (free11): freed, or still in the live map
    for (const auto& [lo, hi] : map) {
        const auto p = ptrs.find(lo);
        void* ptr = p != ptrs.end() ? p->second : nullptr;
        if (!ptr) ++no_ptr;
        for (const auto& [ulo, uhi] : unseen) {
            if (!(ulo < hi && uhi > lo) || !ptr) continue;
            if (keeps && b.s12_alive.contains(ptr)) {
                MapBooks::Add(b.s12_view_kept); // a lower job's view keeps its region
            } else {
                if (keeps) not_kept.push_back(ptr);
                ptr = nullptr; // freed when the live map took it out (before S12)
            }
        }
        v.begins.push_back(lo);
        v.ends.push_back(hi);
        v.ptrs.push_back(ptr);
    }
    if (kept_lock.owns_lock()) kept_lock.unlock();
    // FEAT-SGT-079 (free11): free9's "met one already freed" also counted a region the live map
    // still holds: one a lower job made after the higher job's change it overlaps (a lower job's
    // map change in arrival order: S10's fall-back). Told apart here, with s12_mutex released
    // (the map lock is taken before it elsewhere); either way the live index answers.
    if (!not_kept.empty()) {
        // As the whole-view check below: the map lock only for a draw without `mutex` holding none.
        std::shared_lock<Native::LockTime::LeafSharedMutex> live_lock{buffer_map_mutex, std::defer_lock};
        if (Native::LockTime::FreeCheckNeedsMap()) live_lock.lock();
        for (void* ptr : not_kept) {
            const bool live = std::ranges::find(region_ptrs, ptr) != region_ptrs.end();
            MapBooks::Add(live ? b.s12_view_live : b.s12_view_freed); // freed: must be 0
        }
    }
    v.version = version;
    v.job = job;
    v.max_job = max_job;
    v.filtered = !all;
    v.keeps = keeps; // FEAT-SGT-079 (S12)
    v.taken_in = taken_in; // FEAT-SGT-079 (S14)
    // An intent the log could not keep: the views may miss a change; the live index answers.
    v.off = b.s11_poisoned.load(std::memory_order_relaxed);
    MapBooks::Add(b.s11_builds);
    if (no_ptr) MapBooks::Add(b.s11_no_ptr, no_ptr);
    if (all) {
        // Compared whole with the live index (extents and Regions): every lookup until the next
        // change is covered, not only the sampled ones.
        MapBooks::Add(b.s11_wholes);
        Native::LockTime::NoteFreeRead(Native::LockTime::FreeViewCheck); // FEAT-SGT-079 (free3): a check (check-only class)
        std::shared_lock<Native::LockTime::LeafSharedMutex> check_lock{buffer_map_mutex, std::defer_lock};
        if (Native::LockTime::FreeCheckNeedsMap()) check_lock.lock(); // FEAT-SGT-079 (free7): the live index
        bool same = v.begins == region_begins && v.ends == region_ends && v.ptrs.size() == region_ptrs.size();
        for (size_t i = 0; same && i < v.ptrs.size(); ++i) same = v.ptrs[i] == region_ptrs[i];
        if (region_writers && b.s14_started.load(std::memory_order_relaxed)) { // FEAT-SGT-079 (S14): the take-in count too
            MapBooks::Add(b.s14_taken_checks);
            if (v.taken_in != regions_taken_in) {
                MapBooks::Add(b.s14_taken_differs);
                same = false;
            }
        }
        if (!same) {
            MapBooks::Add(b.s11_whole_differs);
            v.off = true; // the live index answers until the next rebuild
        }
    } else {
        MapBooks::Add(b.s11_filtered); // a higher job's intent left out (in turn: must be 0)
    }
    MapBooks::Add(b.s11_ns, MapNs(from));
}

// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=12, S12): a region taken out of the map (merge or
// grow in MakeRegion, a drop in DropRegionsOver) is extracted whole, its node at the same address
// with its buffer and books, and tied to the intent that took it out (this thread's last). The
// sequencer frees it once it has applied that intent and every job below the intent's job is
// recorded (the owners' done counts against the jobs each queued before it, over every owner):
// no view at or below the stamp can reach it then. A lower job's view that left the intent out
// keeps the region (S11Build), so it reads its own job's region, not the successor. In turn no
// view leaves an intent out: the keeping side is not exercised, only retire -> free.
// FEAT-SGT-079 (free12): a region taken out of the live map is marked kept at once, before the
// index rebuild publishes the intent that took it out. S12Retire marked it only at the make's
// end, after its copies were recorded: a lower job's view built in between met the intent but
// not the mark, left the region out (free9's "met one already freed", 7,354 in the load window)
// and kept that view to its next change, its lookups answered by the live index with the higher
// job's new region, which in GPU order that job's list fills only later. Taken with the map lock
// held (the order is the map lock, then s12_mutex); S12Retire keeps it marked, S12Unhold clears
// one never retired.
void NativeRenderer::S12Hold(const void* ptr) {
    MapBooks& b = Map();
    std::scoped_lock lock{b.s12_mutex};
    b.s12_alive.insert(ptr);
}
void NativeRenderer::S12Unhold(const std::vector<RegionNode>& nodes) {
    MapBooks& b = Map();
    std::scoped_lock lock{b.s12_mutex};
    for (const auto& node : nodes) b.s12_alive.erase(&node.mapped());
}

void NativeRenderer::S12Retire(std::vector<RegionNode>&& nodes, u32 site) {
    const auto from = std::chrono::steady_clock::now();
    MapBooks& b = Map();
    u64 bytes = 0;
    for (const auto& node : nodes) {
        bytes += node.mapped().end - node.mapped().begin;
        if (node.mapped().buffer) { // FEAT-SGT-079 (free14): the handle check's unlink
            Native::DeadHandles::Retiring(node.mapped().buffer->NativeHandle(), Native::DeadHandles::DeadBuffer,
                                          site == 0 ? "a region taken out by a make (merge or grow; S12 keeps it)"
                                                    : "a region taken out by a drop (S12 keeps it)",
                                          node.mapped().begin, node.mapped().end);
        }
    }
    MapBooks::Add(b.s12_retired[std::min<u32>(site, 1)], nodes.size());
    MapBooks::Add(b.s12_retired_bytes, bytes);
    const S12Last last = std::exchange(t_s12_last, S12Last{});
    // FEAT-SGT-079 (free7): with draws running without `mutex`, a draw of a job already taken may
    // still read one of these regions through a memo (its generation test passed before the
    // unlink): they are kept until every job up to the highest taken now is recorded, intent or not.
    namespace L = Native::LockTime;
    const bool free_on = L::FreeConfigured() == 3 && L::g_free_allowed.load(std::memory_order_relaxed);
    const u64 stamp = free_on ? std::max(MapPipe::JobsTaken(), MapPipe::JobNumber()) : 0;
    if (last.seq == 0 && !free_on) {
        MapBooks::Add(b.s12_no_intent, nodes.size()); // no intent to tie them to: freed now, as before
        S12Unhold(nodes); // FEAT-SGT-079 (free12): marked when taken out
        return;
    }
    {
        std::scoped_lock lock{b.s12_mutex};
        // free7: no intent: a key of its own past every intent's, already applied.
        const u64 key = last.seq != 0 ? last.seq : (u64{1} << 63) | ++b.s12_free_keys;
        auto& kept = b.s12_kept[key];
        if (last.seq == 0) {
            kept.applied = true;
            MapBooks::Add(b.s12_free_kept, nodes.size());
        }
        kept.job = last.job;
        kept.stamp = std::max(kept.stamp, stamp);
        kept.flight = MapPipe::FlightMark(); // FEAT-SGT-079 (free9)
        kept.at = from;
        kept.bytes += bytes;
        for (auto& node : nodes) {
            b.s12_alive.insert(&node.mapped());
            kept.nodes.push_back(std::move(node));
        }
        b.s12_kept_count.store(b.s12_kept.size(), std::memory_order_relaxed); // FEAT-SGT-079 (S14)
        b.s12_bytes_now += bytes;
        b.s12_bytes_peak = std::max(b.s12_bytes_peak, b.s12_bytes_now);
    }
    MapBooks::Add(b.s12_recorder_ns, MapNs(from));
}

// FEAT-SGT-079 (free22): see the declaration; under s12_mutex, as the sweep that frees them.
void NativeRenderer::S12KeptOf(u64 job, VAddr begin, VAddr end, std::vector<const Region*>& out) {
    if (job == 0) return;
    MapBooks& b = Map();
    std::scoped_lock lock{b.s12_mutex};
    for (const auto& [key, kept] : b.s12_kept) {
        if (kept.job != job) continue;
        for (const auto& node : kept.nodes) {
            const Region& old = node.mapped();
            if (old.buffer && old.begin < end && old.end > begin) out.push_back(&old);
        }
    }
}

// FEAT-SGT-079 (free35): whether S12 keeps a region over [begin, end) that an intent of a job above `job` (or of no job)
// took out: such a range held GPU data as of `job`, which guest memory need not have.
bool NativeRenderer::S12KeptAbove(u64 job, VAddr begin, VAddr end) {
    MapBooks& b = Map();
    std::scoped_lock lock{b.s12_mutex};
    for (const auto& [key, kept] : b.s12_kept) {
        if (kept.job != 0 && kept.job <= job) continue;
        for (const auto& node : kept.nodes) {
            const Region& old = node.mapped();
            if (old.begin < end && old.end > begin) return true;
        }
    }
    return false;
}

void NativeRenderer::ReportS12() {
    MapBooks& b = Map();
    using B = MapBooks;
    b.S12Sweep(); // what the applies left for a lower job's recording
    size_t kept_now = 0, regions_now = 0, old = 0;
    u64 bytes_now = 0, bytes_peak = 0, oldest_ms = 0;
    const auto now = std::chrono::steady_clock::now();
    {
        std::scoped_lock lock{b.s12_mutex};
        kept_now = b.s12_kept.size();
        regions_now = b.s12_alive.size();
        bytes_now = b.s12_bytes_now;
        bytes_peak = std::exchange(b.s12_bytes_peak, b.s12_bytes_now);
        for (const auto& [seq, kept] : b.s12_kept) {
            const u64 ms = u64(std::chrono::duration_cast<std::chrono::milliseconds>(now - kept.at).count());
            oldest_ms = std::max(oldest_ms, ms);
            if (ms >= 10000) ++old;
        }
    }
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-079 downstream S12 in 10 s (regions taken out kept whole until the sequencer "
                "applied their intent and the jobs below it are recorded): taken out {} by a make (merge "
                "or grow), {} by a drop ({} MB); freed at once as before (no intent) {}; freed by the "
                "sequencer {} ({} MB), longest kept {} jobs, {} us; at their intent's apply a lower job "
                "not yet recorded {} (must be 0 in turn), job books unable to say (freed on the apply; "
                "must be 0) {}; view builds that kept a taken-out region {} (0 in turn), that met one already freed "
                "{} (must be 0; free11: and that met one the live map still holds, made by a lower job after the "
                "higher job's change {}, 0 in turn); now kept {} regions under {} intents, {} MB (peak {} MB), oldest {} ms, "
                "kept 10 s or more {} (must be 0); recorders {} us, sequencer {} us | free7 (draws without "
                "`mutex`): kept with no intent {}, sweeps that kept them for a job taken at the unlink "
                "{}, freed by the 1 s limit with the job books unable to say {} (must be 0)",
                B::Take(b.s12_retired[0]), B::Take(b.s12_retired[1]), B::Take(b.s12_retired_bytes) >> 20,
                B::Take(b.s12_no_intent), B::Take(b.s12_freed), B::Take(b.s12_freed_bytes) >> 20,
                B::Take(b.s12_longest_jobs), B::Take(b.s12_longest_us), B::Take(b.s12_unrecorded),
                B::Take(b.s12_no_witness), B::Take(b.s12_view_kept), B::Take(b.s12_view_freed), B::Take(b.s12_view_live), regions_now,
                kept_now, bytes_now >> 20, bytes_peak >> 20, oldest_ms, old, B::Take(b.s12_recorder_ns) / 1000,
                B::Take(b.s12_ns) / 1000, B::Take(b.s12_free_kept), B::Take(b.s12_free_waits),
                B::Take(b.s12_free_late));
}

void NativeRenderer::S12SequencerSweep() {
    // FEAT-SGT-079 (free7): regions kept for a job taken at their unlink, or with no intent, go
    // once those jobs are recorded: asked at each submit, as KEEPS's.
    MapBooks& b = Map();
    if (b.s12_kept_count.load(std::memory_order_relaxed) != 0) b.S12Sweep();
}

void NativeRenderer::S11Unpublished() {
    MapBooks& b = Map();
    if (!b.s11_started.load(std::memory_order_relaxed)) {
        return; // before the first intent: the first one puts in every extent there is
    }
    if (!b.s11_poisoned.exchange(true, std::memory_order_relaxed)) {
        LOG_WARNING(Render_Vulkan, "FEAT-SGT-079 S11: the region map changed with S10 not in force; "
                                   "region lookups use the live index from now on");
    }
    std::scoped_lock lock{b.s10_mutex};
    b.s10_version.fetch_add(1, std::memory_order_release);
}

void NativeRenderer::ReportS11() {
    MapBooks& b = Map();
    using B = MapBooks;
    b.S11Flush(t_s11_view);
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-079 downstream S11 in 10 s (RegionOver on a recorder in a job reads its "
                "view; counts added every 64 lookups): view lookups {}, outside a job (live index) {}, "
                "view off (S11 not in force yet, or after a mismatch or a lost intent: live index) {}; "
                "answered live for an extent with no usable region (a left-out intent took it out, or "
                "none was carried) {} (must be 0 in turn), on a "
                "view that left out a higher job's intent {} (must be 0 in turn); checked against the "
                "live index {}{}, differs {} (must be 0); views rebuilt {}, compared whole (extents "
                "and regions) {}, differs {} (must be 0), left out a higher job's intent {} (must be "
                "0 in turn), extents with no region {} (must be 0); rebuilding {} us",
                B::Take(b.s11_lookups), B::Take(b.s11_outside), B::Take(b.s11_off_lookups), B::Take(b.s11_stale),
                B::Take(b.s11_filtered_lookups), B::Take(b.s11_checks),
                S11FullCheck() ? " (every lookup)" : " (one in 64)", B::Take(b.s11_differs),
                B::Take(b.s11_builds), B::Take(b.s11_wholes), B::Take(b.s11_whole_differs),
                B::Take(b.s11_filtered), B::Take(b.s11_no_ptr), B::Take(b.s11_ns) / 1000);
}

// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=16, S16): the mirror index as intents, as S10 does
// for the regions. Each rebuild of the live index (every change of mirrors ends in one, under
// buffer_map_mutex held exclusively) publishes what it took out and put in, by (begin, end,
// Mirror), stamped with the job; the thread hands it to the sequencer once the map lock is
// released (V1Emit), and the sequencer applies it in replay order to its own index.
void NativeRenderer::V1Rebuilt() {
    if (!S16()) return; // the whole S9-S15 chain, as the report and the sequencer's apply need
    if (!g_v1_generations.load(std::memory_order_relaxed)) [[unlikely]] V1GenStart(); // views2
    const auto from = std::chrono::steady_clock::now();
    MapBooks& b = Map();
    std::vector<V1Entry> now;
    now.reserve(mirror_begins.size());
    for (size_t i = 0; i < mirror_begins.size(); ++i) now.emplace_back(mirror_begins[i], mirror_ends[i], mirror_ptrs[i]);
    auto in = std::make_shared<V1Intent>();
    std::ranges::set_difference(b.v1_known, now, std::back_inserter(in->removed));
    std::ranges::set_difference(now, b.v1_known, std::back_inserter(in->added));
    if (in->removed.empty() && in->added.empty()) {
        return;
    }
    in->job = MapBooks::Writer().job;
    in->seq = MapSeq();
    in->full = std::make_shared<const std::vector<V1Entry>>(now); // FEAT-SGT-079 (free24)
    in->arrival = ++b.v1_arrivals;
    b.v1_known = std::move(now);
    MapBooks::Add(b.v1_published[in->job != 0 ? 0 : 1]);
    MapBooks::Add(b.v1_removed, in->removed.size());
    MapBooks::Add(b.v1_added, in->added.size());
    {
        std::scoped_lock lock{b.v1_mutex};
        if (b.v1_log.size() >= (size_t{1} << 16)) {
            MapBooks::Add(b.v1_log_over);
            b.v1_poisoned.store(true, std::memory_order_relaxed);
        } else {
            b.v1_log.emplace(in->seq, in);
        }
        b.v1_version.fetch_add(1, std::memory_order_release);
    }
    t_v1_pending.push_back(std::move(in));
    MapBooks::Add(b.v1_recorder_ns, MapNs(from));
}

void NativeRenderer::V1Emit() {
    if (t_v1_pending.empty()) {
        return;
    }
    Native::LockTime::NoteFreeRead(Native::LockTime::FreeMirrorIntents); // FEAT-SGT-079 (free2): MapEmit not read past
    auto pending = std::move(t_v1_pending);
    t_v1_pending.clear();
    Stream* const s = t_ctx ? &t_ctx->stream : nullptr;
    CommandRing* const ring = s && s->list ? s->cmd.Ring() : nullptr;
    const bool in_ring = IsOwnRing(ring); // as MapEmit decides
    MapBooks::Add(Map().v1_emitted[in_ring ? 0 : 1], pending.size());
    for (auto& in : pending) {
        in->in_ring = in_ring; // (read by the sequencer only, after the marker is published)
        auto e = std::make_shared<MapEvent>();
        e->kind = MapEvent::Structure;
        e->seq = in->seq;
        e->mirror = std::move(in);
        MapEmit(std::move(e));
    }
}

// FEAT-SGT-079 (S16): MirrorHolding on a recorder thread in a job answers from that thread's view
// (the sequencer's index + the logged intents of jobs up to its own and those with no job). Each
// rebuilt view is compared whole with the live index (entries and Mirrors), and one lookup in 64
// (every one with SHADGT_RECORDER_B_VIEW_CHECK=1) is checked against it; a difference turns the
// view off (the live index answers) until its next rebuild. An entry a left-out (higher job's)
// intent took out is answered from the live index (counted). Only the structure comes from the
// view: the Mirror's fields (dirty pages, buffer, used frame) are read from the object as before.
bool NativeRenderer::V1Holding(VAddr address, u64 size, Mirror*& found) {
    if (!S16()) return false; // the whole S9-S15 chain (V1Rebuilt publishes nothing without it)
    if (!g_v1_generations.load(std::memory_order_relaxed)) [[unlikely]] V1GenStart(); // views2
    V1View& v = t_v1_view;
    MapBooks& b = Map();
    if (!t_ctx || MapPipe::JobItem() || MapPipe::JobNumber() == 0) {
        if ((++v.outside & (S11Sample - 1)) == 0) b.V1Flush(v);
        return false;
    }
    const u64 job = MapPipe::JobNumber();
    if (v.version != b.v1_version.load(std::memory_order_acquire) ||
        (v.filtered ? job != v.job : job < v.max_job)) {
        const auto from = std::chrono::steady_clock::now();
        b.V1Flush(v);
        std::shared_ptr<const V1Map> snapshot;
        std::vector<std::shared_ptr<const V1Intent>> log;
        u64 version = 0;
        {
            std::scoped_lock lock{b.v1_mutex};
            snapshot = b.v1_snapshot;
            version = b.v1_version.load(std::memory_order_relaxed);
            log.reserve(b.v1_log.size());
            for (const auto& [seq, in] : b.v1_log) log.push_back(in);
        }
        V1Map map = *snapshot;
        std::vector<std::pair<VAddr, VAddr>> unseen; // entries a left-out intent took out
        u64 max_job = 0;
        bool all = true;
        for (const auto& in : log) { // by seq: in turn, job order
            max_job = std::max(max_job, in->job);
            if (in->job != 0 && in->job > job) {
                all = false; // a higher job's: not seen from here
                for (const auto& [lo, hi, ptr] : in->removed) unseen.emplace_back(lo, hi);
                continue;
            }
            for (const auto& [lo, hi, ptr] : in->removed) map.erase(lo);
            for (const auto& [lo, hi, ptr] : in->added) map[lo] = {hi, ptr};
        }
        v.begins.clear();
        v.ends.clear();
        v.ptrs.clear();
        for (const auto& [lo, entry] : map) {
            void* ptr = entry.second;
            for (const auto& [ulo, uhi] : unseen) {
                if (ulo < entry.first && uhi > lo) ptr = nullptr; // the live index answers there
            }
            v.begins.push_back(lo);
            v.ends.push_back(entry.first);
            v.ptrs.push_back(ptr);
        }
        v.version = version;
        v.job = job;
        v.max_job = max_job;
        v.filtered = !all;
        v.off = b.v1_poisoned.load(std::memory_order_relaxed);
        MapBooks::Add(b.v1_builds);
        if (all) {
            MapBooks::Add(b.v1_wholes);
            Native::LockTime::NoteFreeRead(Native::LockTime::FreeViewCheck); // FEAT-SGT-079 (free2): the check reads the live index
            std::shared_lock<Native::LockTime::LeafSharedMutex> check_lock{buffer_map_mutex, std::defer_lock};
            if (Native::LockTime::FreeCheckNeedsMap()) check_lock.lock(); // FEAT-SGT-079 (free7)
            bool same = v.begins == mirror_begins && v.ends == mirror_ends && v.ptrs.size() == mirror_ptrs.size();
            for (size_t i = 0; same && i < v.ptrs.size(); ++i) same = v.ptrs[i] == mirror_ptrs[i];
            if (!same) {
                MapBooks::Add(b.v1_whole_differs);
                v.off = true;
            }
        } else {
            MapBooks::Add(b.v1_filtered); // in turn: must be 0
        }
        MapBooks::Add(b.v1_recorder_ns, MapNs(from));
    }
    if (v.off) {
        if ((++v.off_lookups & (S11Sample - 1)) == 0) b.V1Flush(v);
        return false;
    }
    const size_t i = size_t(std::upper_bound(v.begins.begin(), v.begins.end(), address) - v.begins.begin());
    const bool in_entry = i != 0 && address >= v.begins[i - 1] && address + size <= v.ends[i - 1];
    void* const hit = in_entry ? v.ptrs[i - 1] : nullptr;
    const bool sample = (++v.lookups & (S11Sample - 1)) == 0;
    if (in_entry && !hit) {
        ++v.stale;
        if (sample) b.V1Flush(v);
        return false;
    }
    if ((sample || S11FullCheck()) && !v.filtered) {
        ++v.checks;
        Native::LockTime::NoteFreeRead(Native::LockTime::FreeViewCheck); // FEAT-SGT-079 (free2): the check reads the live index
        std::shared_lock<Native::LockTime::LeafSharedMutex> check_lock{buffer_map_mutex, std::defer_lock};
        if (Native::LockTime::FreeCheckNeedsMap()) check_lock.lock(); // FEAT-SGT-079 (free7)
        const size_t j = size_t(std::upper_bound(mirror_begins.begin(), mirror_begins.end(), address) -
                                mirror_begins.begin());
        void* const live = j != 0 && address >= mirror_begins[j - 1] && address + size <= mirror_ends[j - 1]
                               ? static_cast<void*>(mirror_ptrs[j - 1])
                               : nullptr;
        if (live != hit) {
            ++v.differs;
            v.off = true; // the live index answers until the next rebuild
            static std::atomic<u32> logged{};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 8) {
                LOG_WARNING(Render_Vulkan,
                            "FEAT-SGT-079 S16: job {}'s mirror view answers a lookup at {:#x}+{:#x} "
                            "with a different mirror than the live index",
                            job, address, size);
            }
            if (sample) b.V1Flush(v);
            return false;
        }
    }
    if (sample) b.V1Flush(v);
    found = static_cast<Mirror*>(hit);
    return true;
}

// FEAT-SGT-079 (S16, views2): a generation as of a recorder's job: the live counter less the
// logged bumps of jobs after its own. Every read of the counters goes through here (the memos'
// stores and compares alike), so one job sees one value (free14: for the buffer generations, one
// value while no later job bumps them; a later job's bump changes what is shown, V1GenShown). One read in 64 (every one with
// SHADGT_RECORDER_B_VIEW_CHECK=1) is recomputed under the book's lock and compared with the
// value this thread holds; with no later job's bump logged it is also the live counter. A
// difference turns this thread's values off (the live counters) until its next job.
u64 NativeRenderer::V1GenRead(const std::atomic<u64>& value, u8 which) {
    // Asked ~50,000 times a frame (each buffer's area stamp, each memo): the answer is the job's as
    // long as the live count stands still, since every bump that could change it moves that.
    struct Last {
        u64 job = 0, live = 0, shown = 0;
    };
    static thread_local std::array<Last, V1GenKinds> t_last;
    Last& last = t_last[which & (V1GenKinds - 1)];
    const u64 live = value.load(std::memory_order_acquire);
    const u64 job = MapPipe::JobItem() ? 0 : MapPipe::JobNumber();
    if (job != 0 && last.job == job && last.live == live) return last.shown;
    const u64 shown = V1GenReadBook(value, which);
    last = {value.load(std::memory_order_acquire) == live ? job : 0, live, shown};
    return shown;
}

u64 NativeRenderer::V1GenKept(const std::atomic<u64>& value, u8 which) {
    V1GenBook& g = g_v1_gen;
    which &= V1GenKinds - 1;
    const u64 live = value.load(std::memory_order_acquire);
    const u64 job = t_ctx && !MapPipe::JobItem() ? MapPipe::JobNumber() : 0;
    // (Logged before it is added: one that is in `live` is in the log, unless its job is done with.)
    if (job == 0 || g.logged.load(std::memory_order_acquire) == 0) return live;
    std::scoped_lock lock{g.m};
    for (const auto& [seq, e] : g.log) { // in the order they were made
        if (e.which == which && e.job > job) return std::min(live, e.from);
    }
    return live;
}

u64 NativeRenderer::V1GenReadBook(const std::atomic<u64>& value, u8 which) {
    V1GenThread& t = t_v1_gen;
    V1GenBook& g = g_v1_gen;
    which &= V1GenKinds - 1;
    if (!t_ctx || MapPipe::JobItem() || MapPipe::JobNumber() == 0) {
        if ((++t.outside & 63) == 0) V1GenFlush(t);
        return value.load(std::memory_order_acquire);
    }
    const u64 job = MapPipe::JobNumber();
    if (t.off && t.job[which] == job) {
        if ((++t.off_reads & 63) == 0) V1GenFlush(t);
        return value.load(std::memory_order_acquire);
    }
    // FEAT-SGT-079 (stamps1): nothing logged: every job's value is the live one (a bump logs before
    // it adds, so a live value that has a logged bump in it is never read with an empty log).
    const u64 version_before = g.version.load(std::memory_order_acquire);
    if (const u64 live = value.load(std::memory_order_acquire); g.logged.load(std::memory_order_acquire) == 0) {
        ++t.reads[which];
        if ((++t.fast & 63) == 0 || S11FullCheck()) { // checked: the book unmoved has nothing logged
            ++t.checks[which];
            bool bad = false;
            {
                std::scoped_lock lock{g.m};
                bad = g.version.load(std::memory_order_relaxed) == version_before &&
                      (g.Ahead(which, job) != 0 || value.load(std::memory_order_relaxed) != live);
            }
            if (bad) ++t.differs;
            if ((t.fast & 63) == 0) V1GenFlush(t);
        }
        return live;
    }
    // FEAT-SGT-079 (stamps1): another job, the same book, and no logged bump after either job: the
    // value held is this job's too (no lock, no rebuild).
    const u64 version_now = g.version.load(std::memory_order_acquire);
    if (version_now == t.version[which] && job != t.job[which] && !t.off) {
        const u64 top = g.max_job.load(std::memory_order_acquire);
        if (job >= top && t.job[which] >= top) {
            t.job[which] = job;
            t.ahead[which] = 0; // FEAT-SGT-079 (free14): no later job's bump for either
            ++t.kept;
        }
    }
    if (version_now != t.version[which] || job != t.job[which]) {
        const auto from = std::chrono::steady_clock::now();
        if (job != t.job[which]) t.off = false;
        {
            std::scoped_lock lock{g.m};
            bool left = false;
            t.ahead[which] = g.Ahead(which, job, &left); // FEAT-SGT-079 (free14): kept, for the shown value
            t.value[which] = value.load(std::memory_order_relaxed) - t.ahead[which];
            t.version[which] = g.version.load(std::memory_order_relaxed);
            t.filtered[which] = left;
        }
        if (t.ahead[which] != 0 && which <= 1) v1_shown_apart.fetch_add(1, std::memory_order_relaxed);
        t.job[which] = job;
        if (t.filtered[which]) g.filtered.fetch_add(1, std::memory_order_relaxed); // in turn: 0
        g.rebuilds.fetch_add(1, std::memory_order_relaxed);
        g.ns.fetch_add(MapNs(from), std::memory_order_relaxed);
    }
    const bool sample = (++t.reads[which] & 63) == 0;
    if (sample || S11FullCheck()) {
        ++t.checks[which];
        u64 live = 0, at_job = 0, ahead_now = 0;
        bool left = false, moved = false;
        {
            std::scoped_lock lock{g.m};
            live = value.load(std::memory_order_relaxed);
            ahead_now = g.Ahead(which, job, &left);
            at_job = live - ahead_now;
            moved = g.version.load(std::memory_order_relaxed) != t.version[which];
        }
        // A bump since the held value was made (between the version test and the lock): refreshed,
        // no difference counted.
        if (moved) {
            t.value[which] = at_job;
            t.ahead[which] = ahead_now; // FEAT-SGT-079 (free14)
            t.version[which] = ~u64{0};
        } else if (at_job != t.value[which] || (!left && live != t.value[which])) {
            ++t.differs;
            t.off = true;
            static std::atomic<u32> logged{};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 8) {
                LOG_WARNING(Render_Vulkan,
                            "FEAT-SGT-079 S16: generation {} as of job {} is {} (held {}), the live "
                            "counter {}",
                            which, job, at_job, t.value[which], live);
            }
            if (sample) V1GenFlush(t);
            return live;
        }
    }
    if (sample) V1GenFlush(t);
    return V1GenShown(t.value[which], t.ahead[which], which); // FEAT-SGT-079 (free14)
}

// FEAT-SGT-079 (free14): a bump made as a change with no job, whatever job the calling thread is
// in (seen by every job): a buffer released. Under the book's lock as V1GenBump's.
void NativeRenderer::V1GenBumpNoJob(std::atomic<u64>& value, u8 which) {
    V1GenBook& g = g_v1_gen;
    which &= V1GenKinds - 1;
    std::scoped_lock lock{g.m};
    value.fetch_add(1, std::memory_order_acq_rel);
    g.bumps_free[which].fetch_add(1, std::memory_order_relaxed);
    g.version.fetch_add(1, std::memory_order_release);
}

void NativeRenderer::V1GenBump(std::atomic<u64>& value, u8 which, u64 n) {
    V1GenBook& g = g_v1_gen;
    which &= V1GenKinds - 1;
    const u64 job = MapBooks::Writer().job;
    std::scoped_lock lock{g.m};
    if (job == 0) {
        value.fetch_add(n, std::memory_order_acq_rel);
        g.bumps_free[which].fetch_add(1, std::memory_order_relaxed); // seen by every job
    } else {
        if (g.log.size() >= 4096) { // a cap: the log is cleared (every job then sees every bump), counted
            g.log.clear();
            g.log_over.fetch_add(1, std::memory_order_relaxed);
        }
        g.log.emplace(++g.next_seq, V1GenEntry{job, n, which, value.load(std::memory_order_relaxed)});
        g.logged.store(g.log.size(), std::memory_order_release);
        if (job > g.max_job.load(std::memory_order_relaxed)) g.max_job.store(job, std::memory_order_release);
        g.bumps_job[which].fetch_add(1, std::memory_order_relaxed);
        // FEAT-SGT-079 (stamps1): logged first, then added (the read's fast path relies on it).
        value.fetch_add(n, std::memory_order_acq_rel);
    }
    g.version.fetch_add(1, std::memory_order_release);
}

// FEAT-SGT-079 (S16, views2): a texture memo hit classified for the free-jobs build, by what would
// make its job hard there (counted only). The entry's state_job is the version: a later job's
// write, or an earlier job's that is not recorded yet, is what a job running without the turn
// could not see in time. Per hit, and per job (a job's reasons are added when the thread meets
// its next job).
namespace {
// stamps1: the layer check split: due with the change flag clear (a read only, free) or set (the
// clear and MarkStale: ordered). Every reason but the first is one that makes the job hard.
enum V2Reason : u32 { V2Later, V2EarlierPending, V2Pending, V2RewriteSeen, V2LayerSet, V2LayerRead, V2Reasons };
constexpr u32 V2Hard = ~(1u << V2LayerRead) & ((1u << V2Reasons) - 1);
struct V2Books {
    std::array<std::atomic<u64>, V2Reasons> hits{}, jobs{};
    std::atomic<u64> hits_all{}, hits_free{}, outside{}, jobs_all{}, jobs_any{}, ns{};
};
V2Books g_v2;
struct V2Thread {
    u64 job = 0;
    u32 reasons = 0;
    bool any = false, sampled = false; ///< stamps1: one job in 16 classified (all its hits)
    std::array<u64, V2Reasons> hits{};
    u64 hits_all = 0, hits_free = 0, outside = 0, seq = 0, ns = 0; ///< added at the job change
};
thread_local V2Thread t_v2;
void V2FlushJob(V2Thread& t) {
    const auto add = [](std::atomic<u64>& c, u64& n) {
        if (n) c.fetch_add(std::exchange(n, 0), std::memory_order_relaxed);
    };
    for (u32 r = 0; r < V2Reasons; ++r) add(g_v2.hits[r], t.hits[r]);
    add(g_v2.hits_all, t.hits_all), add(g_v2.hits_free, t.hits_free), add(g_v2.outside, t.outside);
    add(g_v2.ns, t.ns);
    if (!t.any) return;
    g_v2.jobs_all.fetch_add(1, std::memory_order_relaxed);
    if (t.reasons & V2Hard) g_v2.jobs_any.fetch_add(1, std::memory_order_relaxed);
    for (u32 r = t.reasons; r != 0; r &= r - 1) g_v2.jobs[std::countr_zero(r)].fetch_add(1, std::memory_order_relaxed);
    t.any = false;
    t.reasons = 0;
}
/// Whether job n is recorded (true when the job books cannot say: too old, or none).
bool V2JobDone(u64 n) {
    if (!MapPipe::JobBooksOn() || MapPipe::JobsTaken() - n >= MapPipe::JobBooksWindow() / 2) return true;
    for (u32 o = 0; o < MapPipe::OwnerCount(); ++o) {
        const u64 before = MapPipe::OwnerJobsBefore(o, n), through = MapPipe::OwnerJobsBefore(o, n + 1);
        if (through > before) return MapPipe::OwnerJobsDone(o) >= through; // its owner
    }
    return true;
}
} // namespace

void NativeRenderer::V2ClassifyHit(const Native::ImageEntry& e) {
    V2Thread& t = t_v2;
    if (!t_ctx || MapPipe::JobItem() || MapPipe::JobNumber() == 0) {
        if ((++t.outside & 63) == 0) V2FlushJob(t);
        return;
    }
    const u64 job = MapPipe::JobNumber();
    if (t.job != job) {
        V2FlushJob(t);
        t.job = job;
        t.sampled = ((job * 0x9E3779B97F4A7C15ull) >> 60) == 0; // stamps1: one job in 16 by hash (counts scaled by 16)
    }
    if (!t.sampled) return;
    const bool timed = (++t.seq & 63) == 0; // one in 64 timed (ticks scaled by 64; stamps1: the TSC)
    const u64 from = timed ? Native::LockTime::Ticks() : 0;
    u32 reasons = 0;
    const u64 sj = e.state_job.load(std::memory_order_acquire);
    if (sj > job) {
        reasons |= 1u << V2Later;
    } else if (sj != 0 && sj != job && !V2JobDone(sj)) {
        reasons |= 1u << V2EarlierPending;
    }
    if (e.rewrite != Native::ImageEntry::Rewrite::None || e.stencil_clear_pending ||
        e.sources_dirty.load(std::memory_order_relaxed) ||
        (e.from_cpu ? e.needs_upload.load(std::memory_order_acquire)
                    : e.image && e.possible_depth_twin.load(std::memory_order_acquire))) {
        reasons |= 1u << V2Pending;
    }
    if (e.from_cpu && e.gpu_rewritten.load(std::memory_order_relaxed) > e.rewrite_seen) {
        reasons |= 1u << V2RewriteSeen;
    }
    if (e.from_cpu && e.info.resources.layers >= 16 && e.info.guest_size > (4ull << 20)) {
        const bool set = e.layer_hash && e.layer_hash->changed.load(std::memory_order_relaxed);
        reasons |= 1u << (set ? V2LayerSet : V2LayerRead);
    }
    ++t.hits_all;
    t.hits_free += (reasons & V2Hard) == 0;
    for (u32 r = reasons; r != 0; r &= r - 1) ++t.hits[std::countr_zero(r)];
    t.any = true;
    t.reasons |= reasons;
    if (timed) t.ns += 64 * (Native::LockTime::Ticks() - from); // ticks, made ns in the report
}

// FEAT-SGT-079 (S16, views2): the generations go through the book from the first time S16 is
// seen in force. Not at construction: S16 needs SHADGT_RECORDER_B_QUEUE's second queue, which
// is not up yet then (views1 tested it there, so the book never ran). A bump made just before is
// in the live counter and not logged: every job sees it.
void NativeRenderer::V1GenStart() {
    if (g_v1_generations.load(std::memory_order_relaxed) || !S16()) return;
    static std::once_flag once;
    std::call_once(once, [] {
        Native::ImageRegistry::g_gen_bump.store(&NativeRenderer::V1GenBump, std::memory_order_relaxed);
        Native::ImageRegistry::g_gen_read.store(&NativeRenderer::V1GenRead, std::memory_order_relaxed);
        Native::ImageRegistry::g_gen_kept.store(&NativeRenderer::V1GenKept, std::memory_order_relaxed);
        // picture-state versions: the writer's job (a recorder in a job), else 0
        // stamps1: outside a job, where (top two bits): a recorder context with no job, a job item, or no recorder context
        Native::g_state_job.store(+[]() -> u64 {
            if (!t_ctx) return u64{Native::StateNoRecorder} << 62;
            if (MapPipe::JobItem()) return u64{Native::StateJobItem} << 62;
            const u64 job = MapPipe::JobNumber();
            return job != 0 ? job : u64{Native::StateRecorderNoJob} << 62;
        },
                                  std::memory_order_relaxed);
        g_v1_generations.store(true, std::memory_order_release);
        LOG_INFO(Render_Vulkan, "FEAT-SGT-079 S16: the generations are read as of the job from here");
    });
}
void NativeRenderer::ReportV1() {
    V1GenStart();
    MapBooks& b = Map();
    using B = MapBooks;
    b.V1Flush(t_v1_view);
    V1GenFlush(t_v1_gen);
    size_t log_now = 0, map_now = 0;
    {
        std::scoped_lock lock{b.v1_mutex};
        log_now = b.v1_log.size();
        map_now = b.v1_snapshot->size();
    }
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-079 downstream S16 in 10 s (mirror index intents and views; MirrorHolding on a "
                "recorder in a job answers from its view): intents published {} in a job, {} with no "
                "job ({} entries taken out, {} put in), handed over {} in an owner's ring, {} queued; "
                "applied by the sequencer {}: out of job order {} (must be 0), not matching its index "
                "{} (must be 0); log over its cap {} (must be 0); views rebuilt {}, compared whole with "
                "the live index {}, differs {} (must be 0), left out a higher job's intent {} (must be "
                "0 in turn); lookups from the view {}, outside a job (live) {}, view off (live) {}, "
                "answered live for an entry a left-out intent took out {} (must be 0 in turn); checked "
                "{}{}, differs {} (must be 0); now: intents not yet applied {}, the sequencer's index {} "
                "mirrors; recorders {} us, sequencer {} us | free24: the sequencer's index set from the live "
                "state when its log emptied {} (it differed {})",
                B::Take(b.v1_published[0]), B::Take(b.v1_published[1]), B::Take(b.v1_removed),
                B::Take(b.v1_added), B::Take(b.v1_emitted[0]), B::Take(b.v1_emitted[1]), B::Take(b.v1_applied),
                B::Take(b.v1_out_of_order), B::Take(b.v1_mismatch), B::Take(b.v1_log_over), B::Take(b.v1_builds),
                B::Take(b.v1_wholes), B::Take(b.v1_whole_differs), B::Take(b.v1_filtered), B::Take(b.v1_lookups),
                B::Take(b.v1_outside), B::Take(b.v1_off_lookups), B::Take(b.v1_stale), B::Take(b.v1_checks),
                S11FullCheck() ? " (every lookup)" : " (one in 64)", B::Take(b.v1_differs), log_now, map_now,
                B::Take(b.v1_recorder_ns) / 1000, B::Take(b.v1_ns) / 1000, B::Take(b.v1_resyncs),
                B::Take(b.v1_resync_differs));
    V1GenBook& g = g_v1_gen;
    MapBooks::V1GenSweep();
    size_t gen_log = 0;
    {
        std::scoped_lock lock{g.m};
        gen_log = g.log.size();
    }
    const auto take = [](std::atomic<u64>& c) { return c.exchange(0, std::memory_order_relaxed); };
    const auto four = [&](std::array<std::atomic<u64>, V1GenKinds>& c) {
        std::array<u64, V1GenKinds> v{};
        for (u32 k = 0; k < V1GenKinds; ++k) v[k] = take(c[k]);
        return fmt::format("{}/{}/{}/{}", v[0], v[1], v[2], v[3]);
    };
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-079 downstream S16 generations in 10 s (read as of the job on a recorder in a "
                "job; each as buffer/hard/registry/samplers dropped; book {}): bumps in a job {}, with no "
                "job {}; dropped by the sequencer {} (job books unable to say {}); reads as of the job {}, "
                "outside a job (live) {}, off (live) {}; of the reads, with nothing logged (no lock) {}, value kept across jobs {}; checked {}{}, differs {} (must be 0); values "
                "rebuilt {}, a later job's bump left out {} (0 in turn); now logged {}, log over its cap {} (must "
                "be 0); recorders {} us, sequencer {} us",
                g_v1_generations.load(std::memory_order_relaxed) ? "on" : "NOT STARTED", four(g.bumps_job),
                four(g.bumps_free), take(g.folded), take(g.fold_unsure), four(g.reads), take(g.outside),
                take(g.off_reads), take(g.fast), take(g.kept), four(g.checks), S11FullCheck() ? " (every read)" : " (one in 64)",
                take(g.differs), take(g.rebuilds), take(g.filtered), gen_log, take(g.log_over), take(g.ns) / 1000,
                take(g.seq_ns) / 1000);
    // FEAT-SGT-079 (views2): the texture memo hits by what would make their job hard without the
    // turn, and the picture-state writes by whether the writer ran in a recorder's job.
    std::string writes;
    static constexpr std::array<const char*, Native::StateFields> fields{"rewrite", "stencil clear",
                                                                       "depth twin", "sources dirty",
                                                                       "upload due"};
    for (u32 f = 0; f < Native::StateFields; ++f) {
        writes += fmt::format("{}{} {} in a job, not: on a recorder with no job {}, in a job item {}, on no "
                              "recorder (guest CPU write / map / presenter threads) {}", f ? ", " : "", fields[f],
                              take(Native::g_state_writes[f][Native::StateInJob]),
                              take(Native::g_state_writes[f][Native::StateRecorderNoJob]),
                              take(Native::g_state_writes[f][Native::StateJobItem]),
                              take(Native::g_state_writes[f][Native::StateNoRecorder]));
    }
    // stamps1: the classify is timed in TSC ticks; their rate from the steady clock over the period.
    static u64 tick_from = Native::LockTime::Ticks();
    static auto clock_from = std::chrono::steady_clock::now();
    const u64 tick_now = Native::LockTime::Ticks();
    const auto clock_now = std::chrono::steady_clock::now();
    const double period_ns = double(std::chrono::duration_cast<std::chrono::nanoseconds>(clock_now - clock_from).count());
    const double tick_ns = period_ns > 0 && tick_now > tick_from ? double(tick_now - tick_from) / period_ns : 1.0;
    tick_from = tick_now, clock_from = clock_now;
    const auto reason = [&](std::array<std::atomic<u64>, V2Reasons>& c) {
        std::array<u64, V2Reasons> v{};
        for (u32 r = 0; r < V2Reasons; ++r) v[r] = 16 * take(c[r]); // one job in 16
        return fmt::format("written by a later job {}, by an earlier job not yet recorded {}, picture work "
                           "pending (rewrite, stencil clear, sources, upload, twin) {}, rewrite_seen behind {}, "
                           "layer check due with the change flag set (ordered) {}; not a reason: layer check due, "
                           "flag clear (a read) {}",
                           v[0], v[1], v[2], v[3], v[4], v[5]);
    };
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-079 downstream S16 pictures in 10 s (texture memo hits on a recorder in a job; "
                "counted only; stamps1: one job in 16 classified, counts scaled by 16): hits {}, none of the hard reasons {}, outside a job {}; hits by reason: {} | "
                "jobs with a texture memo hit {}, with a reason {}; jobs by reason: {} | picture-state "
                "writes: {}; {} us",
                16 * take(g_v2.hits_all), 16 * take(g_v2.hits_free), take(g_v2.outside), reason(g_v2.hits),
                16 * take(g_v2.jobs_all), 16 * take(g_v2.jobs_any), reason(g_v2.jobs), writes, u64(double(take(g_v2.ns)) / tick_ns / 1000));
}

void NativeRenderer::MapReadPages(MapBook book, VAddr begin, VAddr end, u8 use) {
    MapBooks& b = Map();
    if (t_map_pic != MapPicNone) b.PicRead();
    const MapReader* r = b.Reader();
    if (!r || begin >= end || !b.PageWritten(*r, book)) return;
    u64 n = 0;
    for (VAddr page = begin & ~VAddr{0xfff}; page < end; page += 4096) {
        if (++n > MapReadCap) {
            MapBooks::Add(b.reads_clipped);
            break;
        }
        b.ReadPage(*r, book, page, use);
    }
}

void NativeRenderer::MapLookupSlow() {
    if (t_map_pic != MapPicNone) Map().PicRead();
}

void NativeRenderer::MapListCheck(Stream& s, bool opened, u64 number) {
    // A list: from the Begin() that opens it to its end; its jobs are those stamped at each
    // Begin() while it is open (work recorded with no Begin() is not seen).
    MapBooks& b = Map();
    using Pipe = AmdGpu::DrawPipe;
    if (opened) {
        s.map_list = 0;
        MapBooks::Add(b.lists);
    }
    if (Pipe::JobItem()) {
        MapBooks::Add(b.item_stamps); // a leave or end item carries the next job's number
        return;
    }
    const auto once = [&](u8 bit, MapBooks::Counter& c) {
        if (!(s.map_list & bit)) {
            s.map_list |= bit;
            MapBooks::Add(c);
        }
    };
    if (number == 0) {
        once(1, b.lists_no_job);
        return;
    }
    if ((ContextIndex() != 0) != (MapDealOwner(number) != 0)) once(8, b.lists_owner);
    if (opened || s.job_first == 0) return;
    if ((Pipe::JobInfoOf(number) >> 8) != (Pipe::JobInfoOf(s.job_first) >> 8)) once(2, b.lists_runs);
    if (SpansOtherOwner(s.job_first, number)) once(4, b.lists_spans);
}

void NativeRenderer::ReportMap() {
    MapBooks& b = Map();
    using B = MapBooks;
    const auto tri = [](B::Tri& t) {
        return fmt::format("{}/{}/{}", B::Take(t[0]), B::Take(t[1]), B::Take(t[2]));
    };
    const auto marks = [&](u8 book) {
        return fmt::format("{} set {} cleared", tri(b.marks[book][1]), tri(b.marks[book][0]));
    };
    const auto work = [&](u32 m) {
        return fmt::format("{} works, {} pages, {} KB, {} us, rendering ended {}", B::Take(b.works[m]),
                           B::Take(b.work_pages[m]), B::Take(b.work_bytes[m]) / 1024,
                           B::Take(b.work_ns[m]) / 1000, B::Take(b.work_ended[m]));
    };
    if (!b.logged) {
        b.logged = true;
        LOG_WARNING(Render_Vulkan,
                    "FEAT-SGT-079: SHADGT_RECORDER_B_MAP=1: the region map is counted only (nothing "
                    "placed or decided by it); the reads checked for running ahead need the ahead "
                    "books (SHADGT_RECORDER_B_LOCKS=1 with _QUEUE=1 and _NUMBERS: {}); the "
                    "sequencer's shadow is met by markers in the owners' own rings",
                    AmdGpu::DrawPipe::AheadBooksOn() ? "on" : "off");
    }
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-079 map in 10 s: changes (recorder in a job/recorder outside one/other "
                "thread): regions made {}, grown {}, merged {}, taken in {}, split 0 (none: a drop "
                "takes whole regions), dropped {}; mirrors made {}, dropped {}, dropped CPU-written "
                "{}, evicted cold {}, replaced {}; pending mirrors queued {}, queued again {}, taken "
                "at list starts {}; page marks (pages): region dirty {}, mirror dirty {}, cpu_pages "
                "{}, gpu_pages {}, downloaded_ranges {}; whole ranges cleared {}/{}/{}/{}/{}; page "
                "works: region {}; mirror {}; lists {}: holding more than one run {}, spanning "
                "another owner's jobs {}, with a job of another owner {} (all three must be 0), "
                "with work outside a job {}, item stamps {}; map reads (direct/via uploads/via "
                "flush): source copies {} in {} works, rewrites {} in {} works",
                tri(b.changes[MapRegionMade]), tri(b.changes[MapRegionGrown]),
                tri(b.changes[MapRegionMerged]), tri(b.changes[MapRegionTakenIn]),
                tri(b.changes[MapRegionDropped]), tri(b.changes[MapMirrorMade]),
                tri(b.changes[MapMirrorDropped]), tri(b.changes[MapMirrorDroppedCpu]),
                tri(b.changes[MapMirrorEvicted]), tri(b.changes[MapMirrorReplaced]),
                tri(b.changes[MapPendingQueued]), tri(b.changes[MapPendingRequeued]),
                tri(b.changes[MapPendingTaken]), marks(MapRegionDirty), marks(MapMirrorDirty),
                marks(MapCpuPages), marks(MapGpuPages), marks(MapDownloads),
                B::Take(b.range_clears[MapRegionDirty]), B::Take(b.range_clears[MapMirrorDirty]),
                B::Take(b.range_clears[MapCpuPages]), B::Take(b.range_clears[MapGpuPages]),
                B::Take(b.range_clears[MapDownloads]), work(0), work(1), B::Take(b.lists),
                B::Take(b.lists_runs), B::Take(b.lists_spans), B::Take(b.lists_owner),
                B::Take(b.lists_no_job), B::Take(b.item_stamps), tri(b.pic_reads[MapPicSources]),
                B::Take(b.pic_works[MapPicSources]), tri(b.pic_reads[MapPicRewrite]),
                B::Take(b.pic_works[MapPicRewrite]));

    // Reads by jobs that could start ahead: [upper bound]/[sampled] for each figure.
    std::array<std::array<u64, MapBooksAll>, 2> distinct_reads{}, distinct_writes{};
    u64 distinct_over = B::Take(b.distinct_over);
    {
        std::scoped_lock lock{b.distinct_mutex};
        for (u32 d = 0; d < 2; ++d) {
            for (const u64 key : b.read_keys[d]) ++distinct_reads[d][std::min<u64>(key >> 56, MapBooksAll - 1)];
            for (const u64 key : b.write_keys[d]) ++distinct_writes[d][std::min<u64>(key >> 56, MapBooksAll - 1)];
            b.read_keys[d].clear();
            b.write_keys[d].clear();
        }
    }
    std::array<std::array<std::array<std::array<u64, 4>, 3>, MapBooksAll>, 2> reads{};
    std::array<std::array<u64, MapBooksAll>, 2> converse{};
    for (u32 d = 0; d < 2; ++d) {
        for (u32 k = 0; k < MapBooksAll; ++k) {
            converse[d][k] = B::Take(b.converse[d][k]);
            for (u32 u = 0; u < 3; ++u) {
                for (u32 rep = 0; rep < 4; ++rep) reads[d][k][u][rep] = B::Take(b.reads[d][k][u][rep]);
            }
        }
    }
    const auto sum = [&](u32 d, u32 book_from, u32 book_to, u32 use_from, u32 use_to, u32 rep_from,
                         u32 rep_to) {
        u64 n = 0;
        for (u32 k = book_from; k < book_to; ++k)
            for (u32 u = use_from; u < use_to; ++u)
                for (u32 rep = rep_from; rep < rep_to; ++rep) n += reads[d][k][u][rep];
        return n;
    };
    static constexpr std::array<const char*, MapBooksAll> book_names{
        "region pages", "mirror pages", "cpu_pages", "gpu_pages", "downloaded_ranges", "regions",
        "mirrors"};
    std::string by_book, by_writes;
    for (u32 k = 0; k < MapBooksAll; ++k) {
        by_book += fmt::format("{}{} {}/{} ({}/{})", k ? ", " : "", book_names[k],
                               sum(0, k, k + 1, 0, 3, 0, 4), sum(1, k, k + 1, 0, 3, 0, 4),
                               distinct_reads[0][k], distinct_reads[1][k]);
        by_writes += fmt::format("{}{} {}/{} ({}/{})", k ? ", " : "", book_names[k], converse[0][k],
                                 converse[1][k], distinct_writes[0][k], distinct_writes[1][k]);
    }
    const auto both = [&](u32 use_from, u32 use_to, u32 rep_from, u32 rep_to) {
        return fmt::format("{}/{}", sum(0, 0, MapBooksAll, use_from, use_to, rep_from, rep_to),
                           sum(1, 0, MapBooksAll, use_from, use_to, rep_from, rep_to));
    };
    const auto both_s = [&](u32 rep) { // structure reads only, by repair
        return fmt::format("{}/{}", sum(0, MapRegions, MapBooksAll, 0, 2, rep, rep + 1),
                           sum(1, MapRegions, MapBooksAll, 0, 2, rep, rep + 1));
    };
    // FEAT-SGT-079 (free52): by owner, every owner the books keep ("a/b" at two, "a/b/c" at three).
    std::string jobs_by_owner, reads_by_owner;
    const u32 book_owners = std::min<u32>(MapPipe::OwnerCount(), MapOwnersMax);
    for (u32 o = 0; o < std::max(book_owners, 2u); ++o) {
        jobs_by_owner += fmt::format("{}{}", o ? "/" : "", B::Take(b.jobs_checked[o]));
        reads_by_owner += fmt::format("{}{}", o ? "/" : "", B::Take(b.reads_checked[o]));
    }
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-079 map in 10 s: ahead and the sequencer's shadow: jobs that could start "
                "ahead and read the map {} (first/second owner), {} with no run-start sample; "
                "reads checked {}, clipped at {} pages {}; reads meeting an entry last written by "
                "another owner's lower job after the reader's anchor / and not recorded at the "
                "run's start (events (distinct entries)): {}; by use: value {}, shape {}, books {}; "
                "repair for value and shape reads: none needed {}, a copy between lists {}, not "
                "repairable (a make merging with another owner's make of other extents) {};of them structure: none {}, copy "
                "{}, not repairable {}; writes such a read met (events (distinct)): {}; distinct "
                "books full {}. Shadow: changes by marker {}, queued {} (met {}, dropped {}), a "
                "marker met after one numbered later {} (must be 0); region takes {} ({} pages, {} "
                "with no ring): page set differs {} (must be 0; pages it would skip {}, add {}), "
                "slots that would skip {}, copy kind differs {} of {} pages (must be 0), the model "
                "on the live books differs {} (must be 0); mirror takes {} ({} pages): page set "
                "differs {} (skip {}, add {}), slots that would skip {}; free12: numbers with no job "
                "past the lowest job's next step {}, with no job while a higher job ran (may be filed "
                "before that job's take though written after it) {} (both must be 0 for job order to "
                "be exact); sequencer time {} us",
                jobs_by_owner, B::Take(b.jobs_unsampled),
                reads_by_owner, MapReadCap,
                B::Take(b.reads_clipped), by_book, both(0, 1, 0, 4), both(1, 2, 0, 4),
                both(2, 3, 0, 4), both(0, 2, 0, 1), both(0, 2, 1, 2), both(0, 2, 2, 3), both_s(0),
                both_s(1), both_s(2), by_writes, distinct_over, B::Take(b.events_marked),
                B::Take(b.events_queued), B::Take(b.queued_applied), B::Take(b.queue_dropped),
                B::Take(b.went_back), B::Take(b.takes[0]), B::Take(b.take_pages[0]),
                B::Take(b.takes_no_ring), B::Take(b.set_differs[0]), B::Take(b.would_skip[0]),
                B::Take(b.would_add[0]), B::Take(b.slot_skips[0]), B::Take(b.kind_differs),
                B::Take(b.kind_pages), B::Take(b.model_differs), B::Take(b.takes[1]),
                B::Take(b.take_pages[1]), B::Take(b.set_differs[1]), B::Take(b.would_skip[1]),
                B::Take(b.would_add[1]), B::Take(b.slot_skips[1]),
                g_map_key_spill.exchange(0, std::memory_order_relaxed),
                g_map_key_ahead.exchange(0, std::memory_order_relaxed), B::Take(b.shadow_ns) / 1000);
}

// FEAT-SGT-079 (SHADGT_RECORDER_B_CHURN=1, counting only): what the region and mirror page copies
// and the texture uploads copy, by entry (a region or mirror by its start, a texture by its
// address, a written-back picture by its address): bytes and pages, distinct pages, takes a
// frame, who dirtied the pages, what bound them, whether the bytes differ from the last copy and
// whether the lowest page copied moves from frame to frame. Nothing kept here is read by anything
// but the 10 s lines; with the switch off the hooks return at once and nothing is allocated.
// Addresses, sizes, counts and bind kinds only.
namespace {
thread_local u8 t_churn_use = 0;
constexpr size_t ChurnTopN = 16;
constexpr size_t ChurnDistinctCap = size_t{1} << 16;
constexpr u32 ChurnUseCount = 8;
constexpr u64 ChurnTextureCompareMax = 4ull << 20; // larger textures are not compared
/// Region and mirror pages compared with their last copy: one page in four, by address (the same
/// pages every time, so each is compared with its own last copy), at most ChurnKeptPages of each
/// kind kept (16 MiB each); the rest of the sampled pages are counted as not compared.
bool ChurnSampled(VAddr page) {
    return ((page >> 12) & 3) == 0;
}
constexpr size_t ChurnKeptPages = 4096;
constexpr u64 ChurnPiece = 64; // the compare's piece: how much of a page differs
/// Page dirtiers: 0 the write-back flush only, 1 a CPU write fault only, 2 both, 3 a new mapping,
/// 4 unwatched ahead of a fault (its writes unseen), 5 none seen by these books (a region: pages
/// carried over a region merge or put back; a mirror: FIX-176's changed-with-no-write check, or
/// pages put back when the mirror could not be copied).
constexpr u32 ChurnClasses = 6;
constexpr u8 ChurnBitFlush = 1, ChurnBitCpu = 2;
using ChurnPage = std::array<u8, 4096>;
struct ChurnKept { // a sampled page's last copy, and the frame it was seen (old ones go when full)
    std::unique_ptr<ChurnPage> bytes;
    u64 frame = 0;
};
struct ChurnCmp { // compares, as totals
    u64 sampled = 0, differ = 0, pieces = 0, pieces_differ = 0;
};

struct ChurnPages { // a region or a mirror, by its start
    VAddr end = 0;
    u64 takes = 0, pages = 0, bytes = 0, frames = 0, last_frame = ~u64{0};
    u64 sampled = 0, differ = 0, not_kept = 0, pieces = 0, pieces_differ = 0, first_moves = 0;
    u64 whole_downloads = 0; // region pages wholly downloaded (PERF-SGT-221: no CPU part copied)
    VAddr frame_first = ~VAddr{0}, prev_first = ~VAddr{0};
    std::array<u64, ChurnClasses> by{};
    std::array<u64, ChurnUseCount> use{};
    std::unordered_set<VAddr> distinct;
};
struct ChurnTex { // a texture, by its address
    u64 size = 0, uploads = 0, frames = 0, last_frame = ~u64{0};
    u32 format = 0, width = 0, height = 0;
    bool tiled = false, polled = false;
    std::array<u64, 4> stale{}; // CPU write (or the per-frame poll), unmap, GPU write, none recorded
    u64 compared = 0, blocks = 0, blocks_differ = 0, all_same = 0, moved = 0, wb_hit = 0, gpu_backing = 0;
    u64 last_whole = 0;
    std::vector<u64> hashes; // the last upload's, a 4 KiB block each
};
struct ChurnPic { // a written-back picture, by its address
    u64 size = 0, count = 0, frames = 0, last_frame = ~u64{0};
    u64 region_pages = 0, mirror_pages = 0, remarks = 0;
};
struct ChurnBooks {
    std::mutex mutex;
    std::unordered_map<VAddr, ChurnPages> regions, mirrors;
    std::unordered_map<VAddr, u8> region_bits, mirror_bits; // page: who dirtied it since its copy
    std::unordered_map<VAddr, ChurnKept> region_prev, mirror_prev; // sampled pages
    std::array<ChurnCmp, ChurnClasses> region_cmp{}, mirror_cmp{}; // by dirtier
    u64 region_whole_downloads = 0, textures_not_compared = 0;
    std::unordered_map<VAddr, ChurnTex> textures;
    std::unordered_map<u64, std::pair<VAddr, u64>> recent_whole; // texture bytes: address, frame
    std::unordered_map<VAddr, ChurnPic> pictures;
    std::vector<std::array<u64, 3>> wb_ranges; // begin, end, frame (the last few frames)
    std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
    u64 ns = 0, frames = 0, last_frame = ~u64{0};
    std::array<u64, ChurnClasses> region_by{}, mirror_by{};
    u64 marks[2][2]{}; // [mirror][flush]
};
ChurnBooks& Churn() {
    static ChurnBooks* const books = new ChurnBooks(); // made at the first hook with the switch on
    return *books;
}
struct ChurnClock {
    ChurnBooks& b;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    ~ChurnClock() { // under b.mutex
        b.ns += u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - start).count());
    }
};
void ChurnNoteTake(ChurnPages& e, VAddr begin, VAddr end, u64 frame, VAddr first, u8 use) {
    e.end = end;
    if (e.last_frame != frame) {
        if (e.frame_first != ~VAddr{0}) {
            if (e.prev_first != ~VAddr{0} && e.prev_first != e.frame_first) ++e.first_moves;
            e.prev_first = e.frame_first;
        }
        e.frame_first = ~VAddr{0};
        e.last_frame = frame;
        ++e.frames;
    }
    e.frame_first = std::min(e.frame_first, first);
    ++e.takes;
    ++e.use[std::min<u32>(use, ChurnUseCount - 1)];
    (void)begin;
}
/// A sampled page's bytes against its last copy's, in 64-byte pieces; then kept as the last copy.
void ChurnCompare(ChurnPages& e, ChurnCmp& total, std::unordered_map<VAddr, ChurnKept>& kept,
                  VAddr page, const u8* now, u64 bytes, u64 frame) {
    auto it = kept.find(page);
    if (it == kept.end()) {
        if (kept.size() >= ChurnKeptPages) {
            ++e.not_kept;
            return;
        }
        it = kept.emplace(page, ChurnKept{std::make_unique<ChurnPage>(), frame}).first;
        std::memcpy(it->second.bytes->data(), now, bytes);
        return; // the first copy seen: nothing to compare with
    }
    it->second.frame = frame;
    u8* before = it->second.bytes->data();
    u64 differ = 0, pieces = 0;
    for (u64 at = 0; at < bytes; at += ChurnPiece, ++pieces) {
        const u64 n = std::min<u64>(ChurnPiece, bytes - at);
        differ += std::memcmp(before + at, now + at, n) != 0 ? 1 : 0;
    }
    ++e.sampled;
    e.differ += differ ? 1 : 0;
    e.pieces += pieces;
    e.pieces_differ += differ;
    ++total.sampled;
    total.differ += differ ? 1 : 0;
    total.pieces += pieces;
    total.pieces_differ += differ;
    std::memcpy(before, now, bytes);
}
/// Kept pages not seen for a second go when the store is three quarters full.
void ChurnEvict(std::unordered_map<VAddr, ChurnKept>& kept, u64 frame) {
    if (kept.size() < ChurnKeptPages * 3 / 4) return;
    std::erase_if(kept, [&](const auto& kv) { return kv.second.frame + 60 < frame; });
}
} // namespace

u8 NativeRenderer::ChurnSetUse(u8 use) {
    return std::exchange(t_churn_use, use);
}

u8 NativeRenderer::ChurnUseNow() {
    return t_churn_use;
}

void NativeRenderer::ChurnMarks(bool mirror, bool flush, std::span<const VAddr> pages) {
    if (!ChurnOn() || pages.empty()) return;
    ChurnBooks& b = Churn();
    std::scoped_lock lock{b.mutex};
    ChurnClock clock{b};
    auto& bits = mirror ? b.mirror_bits : b.region_bits;
    for (const VAddr page : pages) bits[Common::AlignDown(page, 4096)] |= flush ? ChurnBitFlush : ChurnBitCpu;
    b.marks[mirror ? 1 : 0][flush ? 1 : 0] += pages.size();
}

void NativeRenderer::ChurnPicture(VAddr address, u64 size, u64 region_pages, u64 mirror_pages,
                                  u64 remarks) {
    if (!ChurnOn()) return;
    ChurnBooks& b = Churn();
    std::scoped_lock lock{b.mutex};
    ChurnClock clock{b};
    ChurnPic& p = b.pictures[address];
    p.size = size;
    ++p.count;
    if (p.last_frame != frame) {
        p.last_frame = frame;
        ++p.frames;
    }
    p.region_pages += region_pages;
    p.mirror_pages += mirror_pages;
    p.remarks += remarks;
    b.wb_ranges.push_back({address, address + size, frame});
}

void NativeRenderer::ChurnRegionTake(VAddr begin, VAddr end, std::span<const VAddr> pages,
                                     std::span<const u8> facts, const u8* cpu_copy) {
    if (!ChurnOn() || pages.empty()) return;
    ChurnBooks& b = Churn();
    std::scoped_lock lock{b.mutex};
    ChurnClock clock{b};
    ChurnPages& e = b.regions[begin];
    ChurnNoteTake(e, begin, end, frame, pages.front(), t_churn_use);
    for (size_t i = 0; i < pages.size(); ++i) {
        const VAddr page = pages[i];
        const u64 bytes = std::min<u64>(4096, end - page);
        const u8 fact = i < facts.size() ? facts[i] : 0;
        u8 bits = 0;
        if (const auto it = b.region_bits.find(page); it != b.region_bits.end()) {
            bits = it->second;
            b.region_bits.erase(it);
        }
        // Pages unwatched ahead of a fault are filed as the CPU's too: the fact goes first.
        const bool flush = (fact & ChurnDownloads) || (bits & ChurnBitFlush);
        const bool cpu = (fact & ChurnSnapshot) || (bits & ChurnBitCpu);
        const u32 c = (fact & ChurnRemapped)                     ? 3
                      : flush && (cpu || (fact & ChurnAhead))    ? 2
                      : flush                                    ? 0
                      : (fact & ChurnAhead) && !(fact & ChurnSnapshot) ? 4
                      : cpu                                      ? 1
                                                                 : 5;
        ++e.by[c];
        ++b.region_by[c];
        ++e.pages;
        e.bytes += bytes;
        if (e.distinct.size() < ChurnDistinctCap) e.distinct.insert(page);
        // The CPU's copy RefreshRegion read (a remapped page is not read). Downloads land after
        // that read, so a download shows in the compare one copy later.
        if (fact & ChurnWholeDownload) {
            ++e.whole_downloads;
            ++b.region_whole_downloads;
        }
        if (cpu_copy && !(fact & ChurnRemapped) && ChurnSampled(page)) {
            ChurnCompare(e, b.region_cmp[c], b.region_prev, page, cpu_copy + i * 4096, bytes, frame);
        }
    }
}

void NativeRenderer::ChurnMirrorTake(VAddr begin, VAddr end, std::span<const VAddr> pages) {
    if (!ChurnOn() || pages.empty()) return;
    ChurnBooks& b = Churn();
    std::scoped_lock lock{b.mutex};
    ChurnClock clock{b};
    ChurnPages& e = b.mirrors[begin];
    ChurnNoteTake(e, begin, end, frame, pages.front(), t_churn_use);
    for (const VAddr page : pages) {
        if (page < begin || page >= end) continue;
        const u64 bytes = std::min<u64>(4096, end - page);
        u8 bits = 0;
        if (const auto it = b.mirror_bits.find(Common::AlignDown(page, 4096)); it != b.mirror_bits.end()) {
            bits = it->second;
            b.mirror_bits.erase(it);
        }
        const u32 c = (bits & ChurnBitFlush) && (bits & ChurnBitCpu) ? 2
                      : (bits & ChurnBitFlush)                       ? 0
                      : (bits & ChurnBitCpu)                         ? 1
                                                                     : 5;
        ++e.by[c];
        ++b.mirror_by[c];
        ++e.pages;
        e.bytes += bytes;
        if (e.distinct.size() < ChurnDistinctCap) e.distinct.insert(page);
        if (ChurnSampled(page)) { // a guarded read of its own (the mirror's copy is the GPU's)
            ChurnPage now;
            if (Core::RytyMemory::GuardedCopy(now.data(), reinterpret_cast<const void*>(page), bytes)) {
                ChurnCompare(e, b.mirror_cmp[c], b.mirror_prev, page, now.data(), bytes, frame);
            }
        }
    }
}

void NativeRenderer::ChurnTextureDue(const Native::ImageEntry& entry, bool polled, bool compare) {
    if (!ChurnOn()) return;
    ChurnBooks& b = Churn();
    std::scoped_lock lock{b.mutex};
    ChurnClock clock{b};
    const VideoCore::ImageInfo& info = entry.info;
    const VAddr address = info.guest_address;
    const u64 size = info.guest_size;
    ChurnTex& t = b.textures[address];
    const u64 last_frame = t.last_frame;
    t.size = size;
    t.format = u32(info.pixel_format);
    t.width = info.size.width;
    t.height = info.size.height;
    t.tiled = info.props.is_tiled;
    t.polled = polled;
    ++t.uploads;
    if (t.last_frame != frame) {
        t.last_frame = frame;
        ++t.frames;
    }
    ++t.stale[entry.last_stale < 3 ? entry.last_stale : 3];
    if (entry.gpu_backing_written.load(std::memory_order_relaxed)) ++t.gpu_backing;
    // A write-back over its range since its last upload (the ranges kept are a few frames').
    const bool wb = std::ranges::any_of(b.wb_ranges, [&](const auto& r) {
        return r[0] < address + size && address < r[1] &&
               (last_frame == ~u64{0} || r[2] >= last_frame);
    });
    if (wb) ++t.wb_hit;
    if (!compare || size == 0 || size > ChurnTextureCompareMax) {
        ++b.textures_not_compared;
        return;
    }
    // Its bytes, a 4 KiB block at a time, against its last upload's (a read of its own).
    const u64 blocks = (size + 4095) / 4096;
    std::vector<u64> hashes(blocks);
    for (u64 i = 0; i < blocks; ++i) {
        hashes[i] = Core::HashGuestBytes(address + i * 4096, std::min<u64>(4096, size - i * 4096));
    }
    const u64 whole = XXH3_64bits(hashes.data(), hashes.size() * sizeof(u64));
    if (t.hashes.size() == blocks) {
        ++t.compared;
        t.blocks += blocks;
        u64 differ = 0;
        for (u64 i = 0; i < blocks; ++i) differ += hashes[i] != t.hashes[i] ? 1 : 0;
        t.blocks_differ += differ;
        if (differ == 0) ++t.all_same;
    }
    // The same bytes at another address in this frame or the last (a ring moving them).
    if (const auto it = b.recent_whole.find(whole); it != b.recent_whole.end() &&
        it->second.first != address && it->second.second + 1 >= frame) {
        ++t.moved;
    }
    b.recent_whole[whole] = {address, frame};
    t.hashes = std::move(hashes);
    t.last_whole = whole;
}

void NativeRenderer::ChurnFrame() {
    if (!ChurnOn()) return;
    ChurnBooks& b = Churn();
    std::unique_lock lock{b.mutex};
    if (b.last_frame != frame) {
        b.last_frame = frame;
        ++b.frames;
        std::erase_if(b.wb_ranges, [&](const auto& r) { return r[2] + 4 < frame; });
        if (b.recent_whole.size() > 65536) {
            std::erase_if(b.recent_whole, [&](const auto& kv) { return kv.second.second + 2 < frame; });
        }
        ChurnEvict(b.region_prev, frame);
        ChurnEvict(b.mirror_prev, frame);
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - b.since < std::chrono::seconds(10)) return;
    b.since = now;
    const auto classes = [](const std::array<u64, ChurnClasses>& by) {
        return fmt::format("write-back flush {}, CPU fault {}, both {}, new mapping {}, unwatched ahead {}, "
                           "none seen {}", by[0], by[1], by[2], by[3], by[4], by[5]);
    };
    const auto uses = [](const std::array<u64, ChurnUseCount>& u) {
        return fmt::format("vertex {}, index {}, shader read {}, shader write {}, texture source {}, "
                           "work-written {}, queued commit {}, other {}",
                           u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[0]);
    };
    // One line a table head and one an entry (a line of 16 entries would be several KB).
    const auto pages_table = [&](const char* what, std::unordered_map<VAddr, ChurnPages>& map) {
        std::vector<std::pair<VAddr, const ChurnPages*>> order;
        u64 total = 0;
        for (const auto& [key, e] : map) {
            if (e.takes) order.emplace_back(key, &e);
            total += e.bytes;
        }
        std::ranges::sort(order, [](const auto& x, const auto& y) { return x.second->bytes > y.second->bytes; });
        LOG_WARNING(Render_Vulkan, "FEAT-SGT-079 churn {} in 10 s: {} copied from, {} KiB; the top {} by bytes:",
                    what, order.size(), total / 1024, ChurnTopN);
        for (size_t i = 0; i < std::min(order.size(), ChurnTopN); ++i) {
            const ChurnPages& e = *order[i].second;
            LOG_WARNING(Render_Vulkan,
                        "FEAT-SGT-079 churn {} #{} {:#x}-{:#x} ({} KiB): {} KiB in {} pages, {} distinct, "
                        "{} takes in {} frames; sampled pages compared {}, differing {}, 64-byte pieces "
                        "differing {}/{}, not kept {}; lowest page copied moved in {} frames; dirtied by "
                        "{} (wholly downloaded {}); bound as {}",
                        what, i + 1, order[i].first, e.end, (e.end - order[i].first) / 1024, e.bytes / 1024,
                        e.pages, e.distinct.size(), e.takes, e.frames, e.sampled, e.differ,
                        e.pieces_differ, e.pieces, e.not_kept, e.first_moves, classes(e.by),
                        e.whole_downloads, uses(e.use));
        }
    };
    const auto compares = [](const std::array<ChurnCmp, ChurnClasses>& by) {
        static constexpr const char* names[ChurnClasses] = {"write-back flush", "CPU fault", "both",
                                                             "new mapping", "unwatched ahead", "none seen"};
        std::string out;
        for (u32 c = 0; c < ChurnClasses; ++c) {
            out += fmt::format("{}{} {} pages ({} differing, 64-byte pieces {}/{})", c ? ", " : "",
                               names[c], by[c].sampled, by[c].differ, by[c].pieces_differ, by[c].pieces);
        }
        return out;
    };
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-079 churn in 10 s: {} frames; page marks: region CPU {} flush {}, mirror CPU "
                "{} flush {}; region pages copied by dirtier: {}; of them wholly downloaded (no CPU part "
                "copied) {}; mirror pages: {}; counting cost {} us (its compares and reads add to the "
                "recorder's time; lock waits not included)",
                b.frames, b.marks[0][0], b.marks[0][1], b.marks[1][0], b.marks[1][1],
                classes(b.region_by), b.region_whole_downloads, classes(b.mirror_by), b.ns / 1000);
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-079 churn compares in 10 s (one page in four, against its last copy), regions: "
                "{}; mirrors: {}",
                compares(b.region_cmp), compares(b.mirror_cmp));
    pages_table("regions", b.regions);
    pages_table("mirrors", b.mirrors);
    {
        std::vector<std::pair<VAddr, const ChurnTex*>> order;
        u64 total = 0, uploads = 0;
        u64 polled = 0, wb_hit = 0, moved = 0, gpu_backing = 0, compared = 0, blocks = 0, blocks_differ = 0,
            all_same = 0;
        std::array<u64, 4> stale{};
        for (const auto& [key, t] : b.textures) {
            if (!t.uploads) continue;
            order.emplace_back(key, &t);
            total += t.size * t.uploads;
            uploads += t.uploads;
            polled += t.polled ? t.uploads : 0;
            wb_hit += t.wb_hit;
            moved += t.moved;
            gpu_backing += t.gpu_backing;
            compared += t.compared;
            blocks += t.blocks;
            blocks_differ += t.blocks_differ;
            all_same += t.all_same;
            for (u32 s = 0; s < 4; ++s) stale[s] += t.stale[s];
        }
        LOG_WARNING(Render_Vulkan,
                    "FEAT-SGT-079 churn textures in 10 s, all: found due {} ({} of polled textures); stale by "
                    "a CPU write or the per-frame poll {}, unmap {}, GPU write {}, none recorded {}; "
                    "GPU-written backing {}; a write-back over it since its last upload {}; the same bytes "
                    "at another address a frame before {}; compared {} (not compared: GPU-backed, under a "
                    "region or over 4 MiB {}): 4 KiB blocks differing {}/{}, all the same {}",
                    uploads, polled, stale[0], stale[1], stale[2], stale[3], gpu_backing, wb_hit, moved,
                    compared, b.textures_not_compared, blocks_differ, blocks, all_same);
        std::ranges::sort(order, [](const auto& x, const auto& y) {
            return x.second->size * x.second->uploads > y.second->size * y.second->uploads;
        });
        LOG_WARNING(Render_Vulkan,
                    "FEAT-SGT-079 churn textures in 10 s: {} textures found due {} times, {} KiB; the top "
                    "{} by bytes (compared: guest memory's bytes, not what an upload from a region reads):",
                    order.size(), uploads, total / 1024, ChurnTopN);
        for (size_t i = 0; i < std::min(order.size(), ChurnTopN); ++i) {
            const ChurnTex& t = *order[i].second;
            LOG_WARNING(Render_Vulkan,
                        "FEAT-SGT-079 churn texture #{} {:#x} ({} KiB, {}x{}, format {}{}{}): due {} in {} "
                        "frames; stale by a CPU write or the per-frame poll {}, unmap {}, GPU write {}, none "
                        "recorded {}; GPU-written backing {}; a write-back over it since its last upload {}; "
                        "compared {}: 4 KiB blocks differing {}/{}, all the same {}; the same bytes at "
                        "another address a frame before {}",
                        i + 1, order[i].first, t.size / 1024, t.width, t.height, t.format,
                        t.tiled ? ", tiled" : "", t.polled ? ", polled per frame" : "", t.uploads, t.frames,
                        t.stale[0], t.stale[1], t.stale[2], t.stale[3], t.gpu_backing, t.wb_hit, t.compared,
                        t.blocks_differ, t.blocks, t.all_same, t.moved);
        }
    }
    {
        std::vector<std::pair<VAddr, const ChurnPic*>> order;
        for (const auto& [key, p] : b.pictures) {
            if (p.count) order.emplace_back(key, &p);
        }
        std::ranges::sort(order, [](const auto& x, const auto& y) {
            return x.second->region_pages + x.second->mirror_pages > y.second->region_pages + y.second->mirror_pages;
        });
        LOG_WARNING(Render_Vulkan, "FEAT-SGT-079 churn write-backs in 10 s: {} pictures; the top {} by pages marked:",
                    order.size(), ChurnTopN);
        for (size_t i = 0; i < std::min(order.size(), ChurnTopN); ++i) {
            const ChurnPic& p = *order[i].second;
            LOG_WARNING(Render_Vulkan,
                        "FEAT-SGT-079 churn write-back #{} {:#x} ({} KiB): written back {} times in {} frames, "
                        "region pages marked {} (already pending {}), mirror pages marked {}",
                        i + 1, order[i].first, p.size / 1024, p.count, p.frames, p.region_pages, p.remarks,
                        p.mirror_pages);
        }
    }
    // The next 10 s start from nothing (the per-page books of the last copy stay).
    b.regions.clear();
    b.mirrors.clear();
    for (auto& [key, t] : b.textures) {
        const u64 keep_frame = t.last_frame;
        auto hashes = std::move(t.hashes);
        t = ChurnTex{};
        t.last_frame = keep_frame;
        t.hashes = std::move(hashes);
    }
    std::erase_if(b.textures, [&](const auto& kv) { return kv.second.last_frame + 600 < frame; });
    b.pictures.clear();
    b.frames = 0;
    b.ns = 0;
    b.region_by = {};
    b.mirror_by = {};
    b.region_cmp = {};
    b.mirror_cmp = {};
    b.region_whole_downloads = 0;
    b.textures_not_compared = 0;
    std::memset(b.marks, 0, sizeof(b.marks));
}

} // namespace Vulkan
