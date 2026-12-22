// REFACTOR-SGT-308: NativeRenderer's buffer and texture bindings, long-lived sets and late binding, moved from vk_rasterizer_native.cpp.
#include <chrono>
#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"
#include "common/bindless_switch.h"
#include "shader_recompiler/bindless_rows.h"
#include "video_core/renderer_vulkan/vk_bindless_heap.h"

namespace Vulkan {

namespace {


// WIDE-030: the same in a copy of a shader's flattened user data (constants the shader reads
// through user data pointers, copied when the draw was set up).
void WidenFlattened(u64 hash, u8* data, u32 size) {
    const float factor = WideFactor();
    if (factor == 1.0f || size < 64) return;
    static thread_local std::vector<float> m;
    m.resize(size / 4);
    std::memcpy(m.data(), data, m.size() * 4);
    FindCameraMatrices(m.data(), m.size(), [&](size_t o, bool rows, float l0, float l1, float l3) {
        for (int c = 0; c < 4; ++c) {
            const size_t i = rows ? o + c : o + c * 4;
            const float v = m[i] * factor;
            std::memcpy(data + i * 4, &v, 4);
        }
        LogWidened("flattened", hash, o * 4, rows, l0, l1, l3);
    });
}
} // namespace

// FEAT-SGT-079 (BUFMEMO): SHADGT_BUFFER_MEMO_ROUTE (see BindBuffers). 0 (unset) off, 1 on, 2 on and
// off in turns every 10 s (BufferRouteFrame, once a frame, sets the arm; a 10 s line in both).
int BufferRouteMode() {
    static const int mode = [] {
        const char* env = std::getenv("SHADGT_BUFFER_MEMO_ROUTE");
        return env && (env[0] == '1' || env[0] == '2') && env[1] == '\0' ? env[0] - '0' : 0;
    }();
    return mode;
}
std::atomic<bool> g_buffer_route_arm{true};
std::atomic<u64> g_buffer_route_checked{0}, g_buffer_route_differs{0};
void BufferRouteThread(); ///< (present) a recorder thread, for the arms' CPU cycles

static bool BufferRouteOn() {
    const int mode = BufferRouteMode();
    if (mode == 0) [[likely]] {
        return false;
    }
    static thread_local const bool registered = (BufferRouteThread(), true);
    (void)registered;
    return mode == 1 || g_buffer_route_arm.load(std::memory_order_relaxed);
}

/// One route hit in 64 (every one with SHADGT_RECORDER_B_VIEW_CHECK=1) runs the whole path.
static bool BufferRouteCheckDue() {
    static const bool every = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_VIEW_CHECK");
        return env && env[0] == '1';
    }();
    static thread_local u32 hits = 0;
    return every || (++hits & 63) == 0;
}

static void BufferRouteChecked(bool same) {
    g_buffer_route_checked.fetch_add(1, std::memory_order_relaxed);
    if (!same) g_buffer_route_differs.fetch_add(1, std::memory_order_relaxed);
}

// FEAT-SGT-079 (HITS, SHADGT_RECORDER_B_HITS=1): see HitsOn in the header. A thread's records and
// its counts (its own slot, read by the 10 s line; written by its thread only, no locked add).
namespace {
enum HitCount : u32 {
    HitTexRecorded,     ///< a quiet texture hit's last-use stamp recorded
    HitTexSame,         ///< a quiet texture hit whose picture was stamped this frame already
    HitSampledRecorded, ///< a sampled-frame stamp recorded (one-off tracking)
    HitMirrorRecorded,  ///< a fresh GuestBuffer hit's mirror stamp recorded
    HitMirrorSame,      ///< ... stamped this frame already
    HitApplies,         ///< applies that had records
    HitApplied,         ///< records applied
    HitApplyNs,         ///< their time
    HitNewer,           ///< a stamp found newer than the record when applied (must be 0)
    HitReaderPending,   ///< a stamp reader ran with this thread's records waiting (must be 0)
    HitSharedLayer,     ///< a quiet test that ran a large layered texture's change check
    HitSharedObserver,  ///< a quiet hit told the one-off observer (test)
    HitSharedLearning,  ///< a route hit told the direct-read learning (PERF-GTS-479)
    HitSharedSort,      ///< a fresh GuestBuffer hit that met CPU writes to sort (run as before)
    HitSharedMirrorAsk, ///< a view hit's first bind of a frame asked MirrorBuffer (run as before)
    // FEAT-SGT-079 (stamps1, HITS=2)
    StampRecUse,        ///< a last-use stamp recorded (a recorder in a job), hit or in-place site
    StampRecSampled,    ///< a sampled-frame stamp recorded
    StampRecMirror,     ///< a mirror used-frame stamp recorded
    StampSame,          ///< a stamp site whose stamp was stored or recorded already (nothing to send)
    StampSends,         ///< marker records sent down an own ring
    StampSent,          ///< records in them
    StampSentLater,     ///< ... sent in a later job than the first record's (they waited for a send point)
    StampNoRing,        ///< records stored in place: no own ring open at the send point (a recorder in a job)
    StampSendNs,        ///< the recorders' send time
    StampApplied,       ///< sequencer: records stored
    StampNewerSeq,      ///< sequencer: the stamp there was newer (kept)
    StampReleased,      ///< sequencer: a record for a released picture or mirror shell (KEEPS)
    StampApplyNs,       ///< sequencer: its time
    StampShadowBelow,   ///< sequencer: a record above its shadow (the shadow missed a stamp; must be 0)
    HitCounts
};
struct alignas(64) HitSlot {
    std::array<std::atomic<u64>, HitCounts> c{};
};
constexpr u32 HitSlots = 16;
std::array<HitSlot, HitSlots> g_hit_slots;
std::atomic<u32> g_hit_slot_count{0};
HitSlot g_hit_overflow; ///< threads past the 16th share one (counts only)
struct HitRecords {
    std::vector<std::pair<Native::ImageEntry*, u64>> textures; ///< frame | 1 << 63: sampled too
    std::vector<std::pair<void*, u64>> mirrors;                ///< Mirror*, frame
    u64 compute_lookups = 0, compute_bindings = 0;
    u32 depth = 0;
    HitSlot* slot = nullptr;
    u64 first_job = 0; ///< FEAT-SGT-079 (stamps1): the job of the oldest record waiting
};
thread_local HitRecords t_hits;
constexpr u64 HitSampledBit = u64{1} << 63;
/// FEAT-SGT-079 (stamps1): stores in place by reason, from any thread (not the per-thread slots:
/// every thread that stamps would claim one): no recorder, job item, recorder with no job.
std::array<std::atomic<u64>, 3> g_stamp_in_place{};
NativeRenderer* g_stamp_renderer = nullptr; ///< set when stamps1 goes in force
constexpr u64 HitNoUseBit = u64{1} << 62; ///< FEAT-SGT-079 (stamps1): a sampled-frame stamp only
constexpr u64 HitFrameMask = HitNoUseBit - 1;
/// FEAT-SGT-079 (stamps1): raises a shadow to at least v.
void StampRaise(std::atomic<u64>& a, u64 v) {
    u64 c = a.load(std::memory_order_relaxed);
    while (c < v && !a.compare_exchange_weak(c, v, std::memory_order_relaxed)) {
    }
}
void StampRaise(u64& plain, u64 v) {
    std::atomic_ref<u64> a{plain};
    u64 c = a.load(std::memory_order_relaxed);
    while (c < v && !a.compare_exchange_weak(c, v, std::memory_order_relaxed)) {
    }
}

HitSlot& OwnHitSlot() {
    HitRecords& h = t_hits;
    if (!h.slot) {
        const u32 at = g_hit_slot_count.fetch_add(1, std::memory_order_relaxed);
        h.slot = at < HitSlots ? &g_hit_slots[at] : &g_hit_overflow;
    }
    return *h.slot;
}
void HitAdd(HitCount which, u64 n = 1) {
    auto& c = OwnHitSlot().c[which];
    c.store(c.load(std::memory_order_relaxed) + n, std::memory_order_relaxed);
}
} // namespace

bool NativeRenderer::HitsOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_HITS");
        return env && (env[0] == '1' || env[0] == '2'); // FEAT-SGT-079 (stamps1): 2 is 1 and more
    }();
    return on;
}

bool NativeRenderer::StampsWanted() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_HITS");
        return env && env[0] == '2';
    }();
    return on;
}

// FEAT-SGT-079 (stamps1): a stamp of a recorder in a job becomes a record (the shadow raised
// at once, so a reader anywhere decides as before); elsewhere it is stored in place, counted.
bool NativeRenderer::StampRecord(Native::ImageEntry& entry, u64 at, u8 what) {
    const u32 out = !t_ctx ? 0 : AmdGpu::DrawPipe::JobItem() ? 1 : AmdGpu::DrawPipe::JobNumber() == 0 ? 2 : 3;
    if (out < 3) return g_stamp_in_place[out].fetch_add(1, std::memory_order_relaxed), false;
    const bool use = (what & 1) && std::max(entry.last_use.load(std::memory_order_relaxed),
                                            entry.last_use_sent.load(std::memory_order_relaxed)) < at;
    const bool sampled = (what & 2) && std::max(entry.sampled_frame.load(std::memory_order_relaxed),
                                                entry.sampled_sent.load(std::memory_order_relaxed)) < at;
    if (!use && !sampled) return HitAdd(StampSame), true;
    if (use) StampRaise(entry.last_use_sent, at), HitAdd(StampRecUse);
    if (sampled) StampRaise(entry.sampled_sent, at), HitAdd(StampRecSampled);
    HitRecords& h = t_hits;
    if (h.textures.empty() && h.mirrors.empty()) h.first_job = AmdGpu::DrawPipe::JobNumber();
    h.textures.emplace_back(&entry, at | (sampled ? HitSampledBit : 0) | (use ? 0 : HitNoUseBit));
    // Out of a hit run (an in-place site): sent now, so no record waits past its job.
    if (h.depth == 0) g_stamp_renderer->HitApply();
    return true;
}

bool NativeRenderer::StampRecordMirror(Mirror& mirror, u64 at) {
    const u32 out = !t_ctx ? 0 : AmdGpu::DrawPipe::JobItem() ? 1 : AmdGpu::DrawPipe::JobNumber() == 0 ? 2 : 3;
    if (out < 3) return g_stamp_in_place[out].fetch_add(1, std::memory_order_relaxed), false;
    if (std::max(std::atomic_ref<u64>(mirror.used_frame).load(std::memory_order_relaxed),
                 std::atomic_ref<u64>(mirror.used_sent).load(std::memory_order_relaxed)) >= at) {
        return HitAdd(StampSame), true;
    }
    StampRaise(mirror.used_sent, at);
    HitAdd(StampRecMirror);
    HitRecords& h = t_hits;
    if (h.textures.empty() && h.mirrors.empty()) h.first_job = AmdGpu::DrawPipe::JobNumber();
    h.mirrors.emplace_back(&mirror, at);
    if (h.depth == 0) g_stamp_renderer->HitApply(); // out of a hit run: sent now
    return true;
}

// The sequencer, replaying a recorder's list: its stamp records stored as a raise (an in-place
// store made since, outside a job, is never moved back; counted as newer).
void NativeRenderer::StampsApply(std::span<const std::pair<Native::ImageEntry*, u64>> textures,
                                 std::span<const std::pair<void*, u64>> mirrors) {
    const bool timed = Native::LockTime::Timed(); // FEAT-SGT-079 (free32): the ns for the HITS line only
    const u64 from = timed ? Native::LockTime::Ticks() : 0;
    u64 newer = 0, released = 0, below = 0;
    const auto store = [&](std::atomic<u64>& a, const std::atomic<u64>& sent, u64 at) {
        if (sent.load(std::memory_order_relaxed) < at) ++below;
        if (a.load(std::memory_order_relaxed) > at) ++newer;
        StampRaise(a, at);
    };
    for (const auto& [entry, stamp] : textures) {
        const u64 at = stamp & HitFrameMask;
        if (entry->keep_state.load(std::memory_order_relaxed) == 2) ++released;
        if (!(stamp & HitNoUseBit)) store(entry->last_use, entry->last_use_sent, at);
        if (stamp & HitSampledBit) store(entry->sampled_frame, entry->sampled_sent, at);
    }
    for (const auto& [pointer, at] : mirrors) {
        Mirror& mirror = *static_cast<Mirror*>(pointer);
        if (std::atomic_ref<u8>(mirror.keep_state).load(std::memory_order_relaxed) == 2) ++released;
        if (std::atomic_ref<u64>(mirror.used_sent).load(std::memory_order_relaxed) < at) ++below;
        if (std::atomic_ref<u64>(mirror.used_frame).load(std::memory_order_relaxed) > at) ++newer;
        StampRaise(mirror.used_frame, at);
    }
    HitAdd(StampApplied, textures.size() + mirrors.size());
    if (newer) HitAdd(StampNewerSeq, newer);
    if (released) HitAdd(StampReleased, released);
    if (below) HitAdd(StampShadowBelow, below);
    if (timed) HitAdd(StampApplyNs, Native::LockTime::Ticks() - from);
}

// A recorder in a job: its records as one marker on its own ring (no new channel: the ring the
// sequencer replays in job order). The vectors are taken.
bool NativeRenderer::StampsSend(std::vector<std::pair<Native::ImageEntry*, u64>>& textures,
                                std::vector<std::pair<void*, u64>>& mirrors) {
    Stream* const s = t_ctx ? &t_ctx->stream : nullptr;
    CommandRing* const ring = s && s->list ? s->cmd.Ring() : nullptr;
    if (!IsOwnRing(ring)) return false;
    const u64 before = ring->Recorded();
    // A few pictures (nearly always) go in the marker itself: the vectors were made here and freed on the
    // command thread, one pair a draw.
    constexpr size_t Few = 6;
    if (mirrors.empty() && textures.size() <= Few) {
        std::array<std::pair<Native::ImageEntry*, u64>, Few> few{};
        std::ranges::copy(textures, few.begin());
        ring->RecordMarker([few, n = textures.size()](Scheduler&) { StampsApply({few.data(), n}, {}); });
    } else {
        ring->RecordMarker([t = std::move(textures), m = std::move(mirrors)](Scheduler&) { StampsApply(t, m); });
    }
    // PERF-SGT-447: a marker is no command; a full barrier right before it is still the last.
    if (s->full_barrier_ring == ring && s->full_barrier_mark == before) {
        s->full_barrier_mark = ring->Recorded();
    }
    textures.clear();
    mirrors.clear();
    return true;
}

bool NativeRenderer::HitRunOpen() {
    return HitsOn() && t_hits.depth != 0;
}

NativeRenderer::HitRun::HitRun(NativeRenderer& renderer) : n{renderer} {
    if (HitsOn()) {
        ++t_hits.depth;
        open = true;
    }
}

NativeRenderer::HitRun::~HitRun() {
    if (open && --t_hits.depth == 0) n.HitApply();
}

void NativeRenderer::HitStampTexture(Native::ImageEntry& entry, bool sampled) {
    if (KeepsOn()) KeepTouch(entry); // FEAT-SGT-079 (KEEPS): a hit on a kept or released picture
    if (Native::g_stamp_record.load(std::memory_order_relaxed)) { // FEAT-SGT-079 (stamps1)
        const u8 what = u8(1 | (sampled ? 2 : 0));
        if (!StampRecord(entry, frame, what)) { // stored in place (counted there)
            entry.last_use.store(frame, std::memory_order_relaxed);
            if (what & 2) entry.sampled_frame.store(frame, std::memory_order_relaxed);
        }
        return;
    }
    const bool use = entry.last_use.load(std::memory_order_relaxed) != frame;
    sampled = sampled && entry.sampled_frame.load(std::memory_order_relaxed) != frame;
    if (use || sampled) {
        t_hits.textures.emplace_back(&entry, frame | (sampled ? HitSampledBit : 0));
        HitAdd(HitTexRecorded);
        if (sampled) HitAdd(HitSampledRecorded);
    } else {
        HitAdd(HitTexSame); // the store would write what is there
    }
}

void NativeRenderer::HitStampMirror(Mirror& mirror) {
    if (KeepsOn()) KeepTouchMirror(mirror); // FEAT-SGT-079 (KEEPS)
    if (Native::g_stamp_record.load(std::memory_order_relaxed)) { // FEAT-SGT-079 (stamps1)
        MirrorStamp(mirror);
        return;
    }
    if (mirror.used_frame != frame) {
        t_hits.mirrors.emplace_back(&mirror, frame);
        HitAdd(HitMirrorRecorded);
    } else {
        HitAdd(HitMirrorSame);
    }
}

void NativeRenderer::HitCountCompute(u32 bindings) {
    ++t_hits.compute_lookups;
    t_hits.compute_bindings += bindings;
}

// The records' stores, in the order made, each what the hit stored before (its frame). Nothing
// between a record and here was other than a hit (every other path applies first), so no picture
// or mirror can have gone and nothing read the stamps; a stamp already newer is counted (must be 0)
// and kept, as a later store would have left it.
void NativeRenderer::HitApply() {
    if (!HitsOn()) [[likely]] {
        return;
    }
    HitRecords& h = t_hits;
    if (h.compute_lookups != 0) {
        stats.compute_texture_lookups += h.compute_lookups;
        stats.compute_texture_bindings += h.compute_bindings;
        h.compute_lookups = h.compute_bindings = 0;
    }
    if (h.textures.empty() && h.mirrors.empty()) {
        return;
    }
    // FEAT-SGT-079 (free32): the clocks feed the HITS line's ns only, read with LOCKTIME=1.
    const bool timed = Native::LockTime::Timed();
    const auto start = timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (Native::g_stamp_record.load(std::memory_order_relaxed)) { // FEAT-SGT-079 (stamps1)
        const u64 n = h.textures.size() + h.mirrors.size();
        if (AmdGpu::DrawPipe::JobNumber() != h.first_job) HitAdd(StampSentLater, n);
        const u64 from = timed ? Native::LockTime::Ticks() : 0;
        if (StampsSend(h.textures, h.mirrors)) {
            HitAdd(StampSends);
            HitAdd(StampSent, n);
            if (timed) HitAdd(StampSendNs, Native::LockTime::Ticks() - from);
            return;
        }
        HitAdd(StampNoRing, n); // stored in place below, as HITS=1
    }
    u64 newer = 0;
    for (const auto& [entry, stamp] : h.textures) {
        const u64 at = stamp & HitFrameMask;
        if (KeepsOn()) KeepTouch(*entry); // FEAT-SGT-079 (KEEPS)
        if (stamp & HitNoUseBit) {
        } else if (entry->last_use.load(std::memory_order_relaxed) > at) {
            ++newer;
        } else {
            entry->last_use.store(at, std::memory_order_relaxed);
        }
        if (stamp & HitSampledBit) {
            if (entry->sampled_frame.load(std::memory_order_relaxed) > at) {
                ++newer;
            } else {
                entry->sampled_frame.store(at, std::memory_order_relaxed);
            }
        }
    }
    for (const auto& [pointer, at] : h.mirrors) {
        Mirror& mirror = *static_cast<Mirror*>(pointer);
        if (KeepsOn()) KeepTouchMirror(mirror); // FEAT-SGT-079 (KEEPS)
        // FEAT-SGT-079 (free7): a relaxed atomic (a draw without `mutex` may apply here too).
        std::atomic_ref<u64> used{mirror.used_frame};
        if (used.load(std::memory_order_relaxed) > at) {
            ++newer;
        } else {
            used.store(at, std::memory_order_relaxed);
        }
    }
    const u64 applied = h.textures.size() + h.mirrors.size();
    Native::LockTime::NoteOrdered(Native::LockTime::OrdStamp); // FEAT-SGT-079 (ordered1)
    h.textures.clear();
    h.mirrors.clear();
    HitAdd(HitApplies);
    HitAdd(HitApplied, applied);
    if (newer) HitAdd(HitNewer, newer);
    if (timed) {
        HitAdd(HitApplyNs, u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now() - start).count()));
    }
}

void NativeRenderer::HitShared(u32 kind) {
    HitAdd(HitCount(HitSharedLayer + std::min<u32>(kind, 4)));
}

void NativeRenderer::HitReaderCheck() {
    if (!HitsOn()) [[likely]] {
        return;
    }
    if (!t_hits.textures.empty() || !t_hits.mirrors.empty()) HitAdd(HitReaderPending);
}

// Every 10 s (the thread that counts the frame): per frame, the records and the hits that needed
// none, the applies and their cost, and the checks (must be 0).
void NativeRenderer::ReportHits() {
    // FEAT-SGT-079 (stamps1): in force once an own ring exists (looked at here, each frame, until then).
    static bool stamps_noted = false;
    if (!stamps_noted && StampsWanted()) {
        if (!KeepsOn()) {
            stamps_noted = true;
            LOG_WARNING(Render_Vulkan, "FEAT-SGT-079 stamps1: not in force (SHADGT_RECORDER_B_HITS=2 needs "
                                       "SHADGT_RECORDER_B_KEEPS=1: a record names a picture until the "
                                       "sequencer meets it); HITS=1 behaviour");
        } else if (a_ring || b_ring) {
            stamps_noted = true;
            g_stamp_renderer = this;
            Native::g_stamp_record.store(&NativeRenderer::StampRecord, std::memory_order_release);
            LOG_INFO(Render_Vulkan, "FEAT-SGT-079 stamps1: in force from frame {}: a recorder's stamps in a "
                                    "job go to the sequencer down its own ring", frame);
        }
    }
    static std::array<u64, HitCounts> seen{};
    static std::chrono::steady_clock::time_point since{};
    static u64 frames = 0;
    ++frames;
    const auto now = std::chrono::steady_clock::now();
    if (since == std::chrono::steady_clock::time_point{}) {
        since = now;
        frames = 0;
        return;
    }
    if (now - since < std::chrono::seconds{10}) {
        return;
    }
    std::array<u64, HitCounts> sum{};
    const u32 slots = std::min(g_hit_slot_count.load(std::memory_order_relaxed), HitSlots);
    for (u32 i = 0; i < slots; ++i) {
        for (u32 k = 0; k < HitCounts; ++k) sum[k] += g_hit_slots[i].c[k].load(std::memory_order_relaxed);
    }
    for (u32 k = 0; k < HitCounts; ++k) sum[k] += g_hit_overflow.c[k].load(std::memory_order_relaxed);
    std::array<u64, HitCounts> d{};
    for (u32 k = 0; k < HitCounts; ++k) d[k] = sum[k] - seen[k];
    seen = sum;
    const double per = frames ? double(frames) : 1.0;
    const double secs = std::chrono::duration<double>(now - since).count();
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-079 (HITS) in {:.1f} s, {} frames (a frame): quiet texture hits recorded {:.1f}, "
                "already stamped this frame {:.1f}, sampled frames recorded {:.1f}; fresh GuestBuffer "
                "mirror hits recorded {:.1f}, already stamped {:.1f}; applies {:.1f} with {:.1f} records; "
                "recorders' apply time {:.1f} us a 10 s (sequencer 0: nothing goes there yet); hits that "
                "still wrote shared state: layer change checks {:.1f}, test observer {:.1f}, learning notes "
                "{:.1f}, CPU writes to sort {:.1f}, mirror asks {:.1f}; checks: stamps newer than the "
                "record {} (must be 0; a guard), stamp readers and droppers with records waiting {} "
                "(must be 0)",
                secs, frames, double(d[HitTexRecorded]) / per, double(d[HitTexSame]) / per,
                double(d[HitSampledRecorded]) / per, double(d[HitMirrorRecorded]) / per,
                double(d[HitMirrorSame]) / per, double(d[HitApplies]) / per,
                double(d[HitApplied]) / per, double(d[HitApplyNs]) / 1e3 * (10.0 / secs),
                double(d[HitSharedLayer]) / per, double(d[HitSharedObserver]) / per,
                double(d[HitSharedLearning]) / per, double(d[HitSharedSort]) / per,
                double(d[HitSharedMirrorAsk]) / per, d[HitNewer],
                d[HitReaderPending]);
    if (Native::g_stamp_record.load(std::memory_order_relaxed)) { // FEAT-SGT-079 (stamps1)
        // TSC ticks to us over the period (the steady clock's rate).
        static u64 tick_from = 0;
        static auto clock_from = now;
        const u64 tick_now = Native::LockTime::Ticks();
        const double period_us = std::chrono::duration<double, std::micro>(now - clock_from).count();
        const double tick_us = tick_from && tick_now > tick_from && period_us > 0
                                   ? double(tick_now - tick_from) / period_us : 0.0;
        tick_from = tick_now, clock_from = now;
        const auto us = [&](u64 ticks) { return tick_us > 0 ? double(ticks) / tick_us * (10.0 / secs) : 0.0; };
        std::string readers;
        static constexpr std::array<const char*, Native::StampReaders> names{
            "find existing", "evict", "superseded", "listed", "oldest kept shadow", "young", "kept scan",
            "keep frames", "recycle", "one-off", "display", "small", "mirror idle", "mirror sweep"};
        static std::array<std::array<u64, 3>, Native::StampReaders> reads_seen{};
        for (u32 r = 0; r < Native::StampReaders; ++r) {
            std::array<u64, 3> v{};
            for (u32 k = 0; k < 3; ++k) {
                const u64 now_k = Native::g_stamp_reads[r][k].load(std::memory_order_relaxed);
                v[k] = now_k - reads_seen[r][k];
                reads_seen[r][k] = now_k;
            }
            if (v[0]) readers += fmt::format("{}{} {}/{}/{}", readers.empty() ? "" : ", ", names[r], v[0], v[1], v[2]);
        }
        static std::array<u64, 3> in_place_seen{};
        std::array<u64, 3> in_place{};
        for (u32 k = 0; k < 3; ++k) {
            const u64 v = g_stamp_in_place[k].load(std::memory_order_relaxed);
            in_place[k] = v - in_place_seen[k];
            in_place_seen[k] = v;
        }
        static std::array<u64, 4> evict_seen{};
        std::array<u64, 4> evict{};
        for (u32 k = 0; k < 4; ++k) {
            const u64 v = Native::g_stamp_evict_where[k].load(std::memory_order_relaxed);
            evict[k] = v - evict_seen[k];
            evict_seen[k] = v;
        }
        constexpr double RecordBytes = 16.0; // a record: a pointer and a frame
        LOG_WARNING(Render_Vulkan,
                    "FEAT-SGT-079 stamps1 in {:.1f} s (a frame): recorded last use {:.1f}, sampled {:.1f}, "
                    "mirror {:.1f}; already stored or recorded {:.1f}; stored in place: no recorder {:.1f}, "
                    "job item {:.1f}, recorder with no job {:.1f}, no own ring at the send {:.1f} | sent "
                    "{:.1f} markers with {:.1f} records ({:.0f} ring bytes a frame), {:.1f} sent in a later job (must be 0); "
                    "sequencer stored {:.1f} (must equal sent over time), kept a newer stamp {:.1f}, released shells {} "
                    "(must be 0), a record above its shadow {} (must be 0) | cost: recorders' "
                    "sends {:.1f} us, sequencer {:.1f} us a 10 s | readers (looked / a record not yet stored / "
                    "decision differs from the stored stamp alone; decided with the larger): {} | EvictImages ran on: no "
                    "recorder {}, a job item {}, a recorder with no job {}, a recorder in a job {}",
                    secs, double(d[StampRecUse]) / per, double(d[StampRecSampled]) / per,
                    double(d[StampRecMirror]) / per, double(d[StampSame]) / per, double(in_place[0]) / per,
                    double(in_place[1]) / per, double(in_place[2]) / per, double(d[StampNoRing]) / per,
                    double(d[StampSends]) / per, double(d[StampSent]) / per,
                    (double(d[StampSent]) * RecordBytes + double(d[StampSends]) * 64.0) / per,
                    double(d[StampSentLater]) / per, double(d[StampApplied]) / per,
                    double(d[StampNewerSeq]) / per, d[StampReleased], d[StampShadowBelow], us(d[StampSendNs]), us(d[StampApplyNs]),
                    readers.empty() ? std::string{"none"} : readers, evict[0], evict[1], evict[2], evict[3]);
    }
    since = now;
    frames = 0;
}


// DIAG-GTS-509: a shader binding as a texture an image a checkerboard draw wrote.
static void NoteCheckerboardRead(VAddr address, u64 program, bool storage) {
    if (!CheckerboardDiagOn()) {
        return;
    }
    {
        std::scoped_lock lock{CheckerboardDiag::mutex};
        if (!CheckerboardDiag::targets.contains(address) || CheckerboardDiag::readers.size() >= 128 ||
            std::ranges::find(CheckerboardDiag::readers, std::pair{address, program}) !=
                CheckerboardDiag::readers.end()) {
            return;
        }
        CheckerboardDiag::readers.emplace_back(address, program);
    }
    LOG_WARNING(Render_Vulkan, "DIAG-GTS-510: shader {:#x} binds as a texture the image {:#x} a "
                               "2-sample-depth draw wrote{}",
                program, address, storage ? " as storage" : "");
}
void NativeRenderer::BindBuffers(const Shader::Info& stage, const AmdGpu::Regs& regs, bool compute,
                                 Shader::Backend::Bindings& binding, DrawBindings& b, u32 first,
                                 u32 last) {
    HitRun hit_run{*this}; // FEAT-SGT-079 (HITS): GuestBuffer's fresh hits' stamps, applied at its end
    const u64 alignment = r.instance.StorageMinAlignment();
#if !defined(NDEBUG)
    if (r.FrameDumpCollecting() && !compute &&
        regs.depth_buffer.DepthAddress() == 0x100ca70000 &&
        stage.sw_stage == Shader::SwStage::Vertex) {
        std::string values;
        for (size_t i = 0; i < std::min<size_t>(stage.flattened_ud_buf.size(), 64); ++i) {
            values += fmt::format(" {}:{:08x}@{:x}", i, stage.flattened_ud_buf[i],
                i < stage.flattened_ud_src.size() ? stage.flattened_ud_src[i] : 0);
        }
        r.FrameDumpEvent(fmt::format("shadow constants vs {:#x}:{}", stage.pgm_hash, values));
    }
    // DIAG-150 (SHADGT_WATCH_SHADERS=<hex,...>): a watched shader's buffers, how they are bound
    // and the first bytes guest memory holds there, and its flattened user data.
    if (Rasterizer::ExposureLogOn()) {
        r.ExposureLogShader(stage, "native"); // FIX-153 (diagnosis)
    }
    static const bool watching = Common::DiagEnv("SHADGT_WATCH_SHADERS") != nullptr;
    const bool watched = watching && IsWatchedShader(stage.pgm_hash);
    static std::atomic<u64> watched_binds{};
    const u64 watched_bind = watched ? ++watched_binds : 0;
    // SHADGT_WATCH_SHADERS_ALL=1: every bind of the watched shaders, not a sample.
    static const bool log_all = Common::DiagEnv("SHADGT_WATCH_SHADERS_ALL") != nullptr;
    const bool log_watched =
        watched && (log_all || watched_bind <= 8 || watched_bind % 300 == 0);
    if (log_watched) {
        std::string flat;
        for (size_t i = 0; i < std::min<size_t>(stage.flattened_ud_buf.size(), 192); ++i) {
            flat += fmt::format(" {:08x}", stage.flattened_ud_buf[i]);
        }
        LOG_WARNING(Render_Vulkan, "DIAG-150: native shader {:#x} use {}: {} dwords flattened:{}",
                    stage.pgm_hash, watched_bind, stage.flattened_ud_buf.size(), flat);
        // FIX-153 (diagnosis): where the walker read each run of flattened dwords.
        std::string sources;
        const auto& src = stage.flattened_ud_src;
        for (size_t i = 0; i < src.size();) {
            size_t j = i + 1;
            while (j < src.size() && src[j] != 0 && src[j] == src[j - 1] + 4) {
                ++j;
            }
            if (src[i] != 0) {
                sources += fmt::format(" [{}..{}] {:#x}", i, j - 1, src[i]);
            }
            i = j;
        }
        LOG_WARNING(Render_Vulkan, "DIAG-150: native shader {:#x} use {} sources:{}",
                    stage.pgm_hash, watched_bind, sources);
    }
#else
    constexpr bool watched = false;
    constexpr bool log_watched = false;
#endif
    // AMD defaults to the validated descriptor-backed buffer path
    // rather than repeating guest page-table walks for each scalar constant load.
    static const bool composition_descriptors = [&] {
        const char* env = std::getenv("SHADGT_COMPOSITION_BUFFER_DESCRIPTORS");
        return env && *env ? env[0] == '1' : r.instance.GetVendorID() == 0x1002;
    }();
    const bool descriptor_composition = composition_descriptors &&
        stage.sw_stage == Shader::SwStage::Fragment && IsSceneCompositionShader(stage.pgm_hash);
    static const bool postprocess_descriptors = [&] {
        const char* env = std::getenv("SHADGT_POSTPROCESS_BUFFER_DESCRIPTORS");
        return env && *env ? env[0] == '1' : r.instance.GetVendorID() == 0x1002;
    }();
    const bool descriptor_postprocess = postprocess_descriptors &&
        stage.sw_stage == Shader::SwStage::Fragment &&
        (stage.pgm_hash == 0x184b619c || stage.pgm_hash == 0x7cd92fb8);
#if !defined(NDEBUG)
    // Diagnostic A/B: retain shader compilation but use descriptor bindings.
    static const bool descriptor_only_a82d2fe = [] {
        const char* value = std::getenv("SHADGT_A82D2FE_DESCRIPTOR_ONLY");
        return value && value[0] == '1';
    }();
    const bool force_descriptor = descriptor_only_a82d2fe &&
        stage.sw_stage == Shader::SwStage::Compute && stage.pgm_hash == 0xa82d2fe;
    static std::atomic<bool> descriptor_diagnostic_logged{};
    if (force_descriptor && !descriptor_diagnostic_logged.exchange(true))
        LOG_WARNING(Render_Vulkan, "DIAG: 0xa82d2fe descriptor-only buffer binding active");
#else
    constexpr bool force_descriptor = false;
#endif
    // OPT-015: the stage set's upload memos (flattened user data, clip planes, D3 table).
    const u32 upload_slot = Shader::Backend::StageSet(u32(stage.sw_stage)) * 3;
    auto* direct = stage.uses_direct && !descriptor_composition && !force_descriptor
        ? r.buffer_cache.GetDirectMemory() : nullptr;
    // D3's table: page table L1 and zero page, then base, size and valid of each buffer read
    // through it.
    static thread_local DirectTableScratch table_scratch;
    auto direct_entries = table_scratch.Begin(stage.buffers.size(), direct != nullptr);
    constexpr u64 GpuAddressLimit = 1ULL << 40;
    // PERF-SGT-468
    auto& bind_memos = Ctx().bind_memos;
    const bool memo_stage = stage.pgm_hash != 0x8aa6e00c && stage.pgm_hash != 0xd0af5a54 &&
                            !BindSplitDiagOn() && !watched && !log_watched && GridVramMode() == 0 &&
                            !Common::DiagnosticsBuilt && !Native::OrderedTiming::Enabled();
    const u64 small_copy_bytes = SmallBufferCopyBytes();
    static const bool bindless = Common::BindlessOn();
    const u32 table_set = Shader::Backend::StageSet(u32(stage.sw_stage));
    last = std::min<u32>(last, u32(stage.buffers.size()));
    for (u32 buffer_index = first; buffer_index < last; ++buffer_index) {
        const auto& desc = stage.buffers[buffer_index];
        ChurnScope churn_use{desc.is_written ? ChurnShaderWrite : ChurnShaderRead}; // FEAT-SGT-079 (CHURN)
        vk::DescriptorBufferInfo info{VK_NULL_HANDLE, 0, VK_WHOLE_SIZE};
        if (bindless && binding.buffer < b.push.buf_offsets.size()) {
            b.push.buf_offsets[binding.buffer] = 0; // FEAT-SGT-082: this buffer's adjust, if any
        }
        u64 bind_base = 0, bind_size = 0; // FEAT-SGT-079 (free18): for a null one's note
        if (desc.IsSpecial()) {
            HitApply(); // FEAT-SGT-079 (HITS): uploads may begin a list
            switch (desc.buffer_type) {
            case Shader::BufferType::GdsBuffer:
                info = {Handle<VkBuffer_T>(gds->NativeHandle()), 0, gds->Size()};
                break;
            case Shader::BufferType::Flatbuf: {
                const u32 size = static_cast<u32>(stage.flattened_ud_buf.size() * sizeof(u32));
                if (size != 0) {
                    const auto [buffer, offset, data] = Allocate(size, alignment);
                    std::memcpy(data, stage.flattened_ud_buf.data(), size);
                    if (Ctx().widen_flat && stage.sw_stage == Shader::SwStage::Vertex) {
                        WidenFlattened(stage.pgm_hash, reinterpret_cast<u8*>(data), size); // WIDE-030
                    }
                    info = {buffer, offset, size};
                }
                if (watched) {
                    CompareFlatSources(stage); // DIAG-211 (diagnosis)
                }
#ifdef SHADGT_DIAGNOSTICS
                if (g_note_stale_flats.On()) {
                    NoteStaleFlats(stage); // DIAG-237 (diagnosis)
                }
#endif
                break;
            }
            case Shader::BufferType::ClipPlanes:
                if (regs.clipper_control.user_clip_plane_enable != 0) {
                    std::array<float, AmdGpu::NUM_CLIP_PLANES * 4> planes{};
                    for (u32 i = 0; i < AmdGpu::NUM_CLIP_PLANES; ++i) {
                        const auto& plane = regs.clip_user_data[i];
                        planes[i * 4 + 0] = std::bit_cast<float>(plane.data_x);
                        planes[i * 4 + 1] = std::bit_cast<float>(plane.data_y);
                        planes[i * 4 + 2] = std::bit_cast<float>(plane.data_z);
                        planes[i * 4 + 3] = std::bit_cast<float>(plane.data_w);
                    }
                    const auto [buffer, offset] = UploadBytes(upload_slot + 1, planes.data(),
                                                              sizeof(planes), alignment); // OPT-015
                    info = {buffer, offset, sizeof(planes)};
                }
                break;
            case Shader::BufferType::DirectTable: {
                auto* memory = r.buffer_cache.GetDirectMemory();
                const auto table = table_scratch.Pack(stage.buffers.size(), direct_entries, memory);
                if (memory) {
                    Shader::DirectLearning::NoteBind(stage.pgm_hash, table.subspan(1), [&](u32 slot) {
                        return stage.buffers[slot].IsDirectEligible();
                    });
                }
                if (bindless) {
                    break; // FEAT-SGT-082: the stage's bindless table holds these rows
                }
                const u32 bytes = static_cast<u32>(table.size_bytes());
                const auto [buffer, offset] = UploadBytes(upload_slot + 2, table.data(), bytes, alignment);
                info = {buffer, offset, bytes};
                break;
            }
            case Shader::BufferType::SharedMemory: {
                const auto& cs_program = r.liverpool->DrawCsRegs();
                const u64 lds_size =
                    std::max<u64>(u64(cs_program.SharedMemSize()) * cs_program.NumWorkgroups(), 16);
                // GCN LDS is undefined when a workgroup starts: one GPU-only buffer serves every
                // dispatch (they are separated by barriers).
                if (!lds || lds->Size() < lds_size) {
                    lds = device->CreateBuffer({
                        .size = std::max<u64>(Common::AlignUp(lds_size, 1_MB), 4_MB),
                        .usage = Native::Rhi::BufferUsageStorage,
                        .memory = Native::Rhi::MemoryKind::DeviceLocal,
                        .name = "native lds",
                    });
                }
                if (lds) {
                    info = {Handle<VkBuffer_T>(lds->NativeHandle()), 0, lds_size};
                }
                break;
            }
            default: {
                static std::atomic<u32> logged{};
                if (Sample(logged)) {
                    LOG_WARNING(Render_Vulkan,
                                "NAT-101: shader {:#x} uses buffer type {}, not supported in "
                                "native mode; bound empty",
                                stage.pgm_hash, u32(desc.buffer_type));
                }
                break;
            }
            }
        } else {
            const auto vsharp = desc.GetSharp(stage);
            Native::LockTime::LookupClock lookup_time{Native::LockTime::BufNotEligible}; // FEAT-SGT-079 (LOCKTIME)
            const u64 base = vsharp.base_address;
            const u64 sharp_size = vsharp.GetSize();
            if (GpuMarkers::On()) { // DIAG-SGT-474 (how it is bound is not followed here)
                GpuMarkers::NoteRange('b', base, sharp_size, buffer_index, u8(stage.sw_stage), 5,
                                      desc.is_written);
            }
            bind_base = base, bind_size = sharp_size; // FEAT-SGT-079 (free18)
            // PERF-SGT-457 (SHADGT_BUFFER_BIND_MEMO=0: off, =check: the full path still runs and
            // its answer is compared): a buffer read in place resolves to the same imported view
            // and offset while nothing it was resolved from has changed, so the answer is
            // remembered by address, size and the descriptor properties the path below tests.
            // What it was resolved from: the regions, mirrors and mappings (buffer_generation
            // and unmap_generation), the imported views (their epoch) and the end of the game's
            // per-frame memory; the listed ranges behind the cuts are fixed at start. In GT7's
            // cockpit view 90% of 19,500 such binds a frame repeat an earlier one, each at about
            // a quarter of the full path's cost. The table is small on purpose: at 1 MB its own
            // lines pushed the recorder's data out of the cache and took back most of the gain.
            static const int memo_mode = [] {
                const char* env = std::getenv("SHADGT_BUFFER_BIND_MEMO");
#if !defined(NDEBUG)
                // A hit skips this path's debug probes and watches: off unless asked for.
                if (!env || !*env) return 0;
#endif
                return !env || !*env ? 1 : env[0] == '0' ? 0 : env[0] == 'c' ? 2 : 1;
            }();
            BufferBindMemo* memo_set = nullptr;
            BufferBindMemo* memo_found = nullptr; // the entry holding this key
            bool memo_one_way = false; // FEAT-SGT-083 (M3): memo_set is a retained draw's slot
            BufferBindMemo verify_memo{}; // FEAT-SGT-084: a vouched answer, checked (verify phase)
            bool verify_vouched = false;
            BufferBindMemo* shared_buffer_set = nullptr; // and the shared set its answer also goes to
            bool memo_hit = false, memo_bound = false;
            bool memo_in_view = false, memo_mirror_try = false;
            u32 memo_adjust = 0;
            const u64 memo_key = (sharp_size << 8) | 0x80 |
                                 (vsharp.num_records == UINT32_MAX ? 1 : 0) |
                                 (desc.IsDirectCandidate() ? 2 : 0) | (desc.NoDirect() ? 4 : 0) |
                                 (desc.IsDirectEligible() ? 8 : 0) |
                                 (descriptor_postprocess ? 16 : 0) | (direct ? 32 : 0);
            // Each of the three only ever counts up, so their sum moves when any does.
            // FEAT-SGT-084 (by range): the epoch is buffer_generation alone, an older one good
            // while the stamps over the buffer say unchanged; unmaps, view imports, hard changes
            // and the per-frame end go in the cut (each moves every memo, as before). The two
            // ways' cuts never match, so a memo made one way never passes the other's check.
            const bool by_range = Native::RangeMemosOn();
            // FEAT-SGT-079 (free14; the sums of the other way): mixed, not summed: a generation read
            // as of a job may be lower than one read before (a later job's bump left out), and a sum
            // then met an older one after the view epoch moved (a view unmapped) by as much.
            const auto binding_epoch = [&] {
                return by_range ? RangeEpoch()
                                : (u64(buffer_generation) + UnmarkedReleases()) * 0x9E3779B97F4A7C15ull ^ // free47
                                      unmap_generation.load(std::memory_order_acquire) * 0xC2B2AE3D27D4EB4Full ^
                                      VideoCore::DirectMemory::ImportedViewEpoch();
            };
            const auto binding_cut = [&] {
                return by_range ? RangeCut(VideoCore::DirectMemory::ImportedViewEpoch()) : PerFrameEnd();
            };
            const u64 memo_epoch = binding_epoch();
            const u64 memo_cut = binding_cut();
            if (!(memo_mode != 0 && memo_stage && !desc.is_written && base != 0 && sharp_size != 0 &&
                  sharp_size < GpuAddressLimit)) {
                Native::MemoCount(sharp_size != 0 && sharp_size <= small_copy_bytes ? Native::MemoBufSmall
                                                                                   : Native::MemoBufNotMemo);
            }
            const u32 memo_frame = static_cast<u32>(frame) & 0x7fffffffu;
            // FEAT-SGT-079 (BUFMEMO; SHADGT_BUFFER_MEMO_ROUTE=1 on, 2 = on and off in turns every
            // 10 s; off by default): the memo above remembers only binds that ended in an imported
            // view. A read that goes on to GuestBuffer (a mirror, a region, a copy) was never
            // remembered (and its entry was cleared), so it took the whole path below every time:
            // the readable cut, the per-frame and listed cuts, the region, mirror and direct-read
            // tests, and only then GuestBuffer, which has its own memo (OPT-003) and its own checks.
            // In GT7's paused Tokyo replay about 12,500 lookups a frame found no entry, nearly all of
            // them bound through GuestBuffer (5.15 ms of the two recorders' time, GuestBuffer's
            // included). This table remembers what that path decided (the size after the cuts,
            // whether a mirror is asked for, whether the buffer is copied, whether the direct-read
            // learning was told) under the epoch and cut of the memo above, and a hit asks GuestBuffer
            // with exactly those arguments: what is bound, and every check of the region, mirror or
            // copy behind it, stays GuestBuffer's. The two inputs the epoch does not cover are looked
            // at again at each hit: whether GPU work wrote the range lately (the small-buffer copy)
            // and the menus' snapshot limit. A thread's own table (no recorder reads another's).
            // Off: not looked at, nothing stored. One hit in 64 (every one with
            // SHADGT_RECORDER_B_VIEW_CHECK=1) runs the whole path instead and compares its decisions.
            struct alignas(32) BufferRouteMemo {
                u64 base = 0, key = 0, epoch = 0;
                u32 size = 0;  // as GuestBuffer was asked (after the cuts)
                u32 flags = 0; // RouteValid, RouteMirror, ...
            };
            enum : u32 {
                RouteValid = 1, RouteMirror = 2, RouteCopy = 4, RouteNote = 8, RouteMenus = 16,
                RouteNewer = 32, // the way stored last of its set
            };
            constexpr u32 RouteSets = 2048; // two ways each, 128 KB
            const bool route_on = memo_mode == 1 && BufferRouteOn();
            static thread_local std::unique_ptr<BufferRouteMemo[]> route_memos;
            static thread_local u64 route_cut = 0;
            BufferRouteMemo* route_set = nullptr;
            BufferRouteMemo* route_found = nullptr;
            BufferRouteMemo route_check{}; // a hit run the whole way, to compare
            bool route_checking = false;
            // What the whole path decided, when it asked GuestBuffer.
            bool route_called = false, route_bound = false, route_mirror = false, route_copy = false,
                 route_note = false;
            u64 route_size = 0;
            u8 bound_how = 0; // FEAT-SGT-079 (LOCKTIME): 1 page table, 2 imported view, 3 GuestBuffer
            u64 memo_mixed = 0;
            if (memo_mode != 0 && memo_stage && !desc.is_written &&
                base != 0 && sharp_size != 0 && sharp_size < GpuAddressLimit) {
                lookup_time.Set(Native::LockTime::BufNoEntry);
                if (!bind_memos) {
                    bind_memos = std::make_unique<BufferBindMemo[]>(BindMemoSets * 2);
                }
                const auto shared_set = [&] {
                    const u64 mixed = (base ^ (memo_key << 20)) * 0x9E3779B97F4A7C15ull;
                    memo_mixed = mixed; // FEAT-SGT-079 (BUFMEMO)
                    return &bind_memos[(mixed >> 56) * 2];
                };
                if (RetainedSlots* const slots = Ctx().active_slots) {
                    // FEAT-SGT-083 (M3): the retained draw's own memo for this slot (one way);
                    // when it holds another buffer, the shared memo's answer is taken into it.
                    const u32 at = Ctx().buffer_cursor++;
                    shared_buffer_set = shared_set();
                    if (at < slots->buffers.size()) {
                        memo_set = &slots->buffers[at];
                        memo_one_way = true;
                        const bool same = memo_set->base == base && memo_set->key == memo_key;
                        if (same && memo_set->epoch == memo_epoch && memo_set->cut == memo_cut) {
                            ++retained.counts[39]; // answered by the record as it is
                        } else {
                            // The shared memo's answer when it is this buffer's (or this slot
                            // held another): taken into the record, then checked as there.
                            const BufferBindMemo* shared =
                                shared_buffer_set[0].base == base && shared_buffer_set[0].key == memo_key
                                    ? &shared_buffer_set[0]
                                : shared_buffer_set[1].base == base && shared_buffer_set[1].key == memo_key
                                    ? &shared_buffer_set[1]
                                    : nullptr;
                            if (shared) {
                                *memo_set = *shared;
                            } else if (!same) {
                                *memo_set = {};
                            }
                            ++retained.counts[40];
                        }
                        if (memo_set->base == base && memo_set->key == memo_key) {
                            memo_found = memo_set;
                        }
                    } else {
                        memo_set = shared_buffer_set;
                        shared_buffer_set = nullptr;
                        if (memo_set[0].base == base && memo_set[0].key == memo_key) {
                            memo_found = &memo_set[0];
                        } else if (memo_set[1].base == base && memo_set[1].key == memo_key) {
                            memo_found = &memo_set[1];
                        }
                    }
                } else {
                    memo_set = shared_set();
                    if (memo_set[0].base == base && memo_set[0].key == memo_key) {
                        memo_found = &memo_set[0];
                    } else if (memo_set[1].base == base && memo_set[1].key == memo_key) {
                        memo_found = &memo_set[1];
                    }
                }
                // PERF-SGT-462: not what may be copied when recorded (its size as bound, after
                // the cuts: the V#'s own is often far larger). A copy is never remembered.
                // FEAT-SGT-084: an older memo the stamps over its buffer vouch for. Never in the
                // listed in-place ranges or GT7's per-frame memory (FIX-GTS-520: the same addresses
                // bind in place for some work and through a region for other, every frame).
                bool vouched = false;
                if (memo_found && by_range && memo_found->epoch != memo_epoch &&
                    memo_found->cut == memo_cut && memo_found->epoch < memo_epoch) {
                    if (ListedInPlace(base, sharp_size)) {
                        Native::MemoCount(Native::MemoBufListed);
                    } else if (const int untouched =
                                   BuffersUntouched(memo_found->epoch, base, base + sharp_size);
                               untouched == 1) {
                        vouched = true;
                    } else {
                        Native::MemoCount(untouched == 0 ? Native::MemoBufTouched : Native::MemoBufWide);
                    }
                } else if (!memo_found) {
                    Native::MemoCount(sharp_size <= small_copy_bytes ? Native::MemoBufSmall
                                                                     : Native::MemoBufNone);
                } else if (memo_found->cut != memo_cut) {
                    Native::MemoCount(Native::MemoBufCut);
                } else if (memo_found->epoch != memo_epoch) {
                    Native::MemoCount(Native::MemoBufTouched);
                }
                memo_hit = memo_found && (memo_found->epoch == memo_epoch || vouched) &&
                           memo_found->cut == memo_cut &&
                           (!(memo_found->frame_try & 0x80000000u) ||
                            (memo_found->frame_try & 0x7fffffffu) == memo_frame) &&
                           memo_found->info.range - memo_found->adjust >
                               std::max(small_copy_bytes, SnapshotBelow());
                if (memo_found && (memo_found->epoch == memo_epoch || vouched) &&
                    memo_found->cut == memo_cut && !memo_hit) {
                    Native::MemoCount((memo_found->frame_try & 0x80000000u) &&
                                              (memo_found->frame_try & 0x7fffffffu) != memo_frame
                                          ? Native::MemoBufFrameTry
                                          : Native::MemoBufSmall);
                }
                // FEAT-SGT-079 (free14): the safety net: an answer naming a buffer in the dead set
                // is forgotten; the whole path answers (counted: must be 0).
                if (memo_hit && Native::DeadHandles::IsDead(u64(VkBuffer(memo_found->info.buffer)),
                                                            Native::DeadHandles::DeadBuffer)) [[unlikely]] {
                    dead_refused[RefuseBindMemo].fetch_add(1, std::memory_order_relaxed);
                    memo_found->cut = ~memo_cut; // (whatever the epochs and stamps say)
                    memo_hit = false;
                }
                if (memo_hit) {
                    Native::MemoCount(vouched ? Native::MemoBufStampYes : Native::MemoBufSame);
                    if (vouched && Native::g_range_verify.load(std::memory_order_relaxed)) {
                        // Verify phase: the full path binds it, then is compared with this.
                        verify_memo = *memo_found;
                        verify_vouched = true;
                        memo_hit = false;
                    } else if (vouched) {
                        memo_found->epoch = memo_epoch; // good to here
                    }
                }
                if (memo_hit && memo_mode == 1) {
                    const u64 size = memo_found->info.range - memo_found->adjust;
                    if ((memo_found->frame_try & 0x7fffffffu) != memo_frame) {
                        memo_found->frame_try = memo_frame;
                    }
                    info = memo_found->info;
                    b.push.AddOffset(binding.buffer, memo_found->adjust);
                    Ctx().last_bound = Bound::InPlace;
                    g_bind_hash = stage.pgm_hash; // DIAG-SGT-003
                    if (vsharp.GetStride() == 144) {
                        b.diag_records = base; // DIAG-214 (diagnosis)
                    }
                    if (InPlaceSampled()) {
                        in_place.Note(BoundKind(3), base, size); // NAT-142
                    }
                    memo_bound = true;
                }
                if (memo_found) lookup_time.Set(memo_bound ? Native::LockTime::BufMemoHit : Native::LockTime::BufStale);
                if (Native::LockTime::Timed()) { // FEAT-SGT-079 (LOCKTIME): what moved, and why entries go stale
                    namespace L = Native::LockTime;
                    static thread_local std::array<u64, 4> moved_seen{};
                    const std::array<u64, 4> now{u64(buffer_generation) + UnmarkedReleases(), // free47
                                                 unmap_generation.load(std::memory_order_relaxed),
                                                 VideoCore::DirectMemory::ImportedViewEpoch(), memo_cut};
                    for (u32 k = 0; k < 4; ++k) {
                        if (now[k] != moved_seen[k]) L::NoteLookup(L::Lookup(L::MovedBufferGeneration + k));
                    }
                    moved_seen = now;
                    if (memo_found && !memo_bound && memo_found->epoch == memo_epoch &&
                        memo_found->cut == memo_cut) {
                        L::NoteLookup(L::ViewStaleSmall); // stored at or under the copy limit
                    }
                }
                if (route_on && !memo_bound) { // FEAT-SGT-079 (BUFMEMO)
                    if (!route_memos) {
                        route_memos = std::make_unique<BufferRouteMemo[]>(RouteSets * 2);
                        route_cut = memo_cut;
                    }
                    if (route_cut != memo_cut) { // the per-frame memory's end moved: all go
                        std::fill_n(route_memos.get(), RouteSets * 2, BufferRouteMemo{});
                        route_cut = memo_cut;
                    }
                    route_set = &route_memos[((memo_mixed >> 53) & (RouteSets - 1)) * 2];
                    for (u32 way = 0; way < 2; ++way) {
                        if ((route_set[way].flags & RouteValid) && route_set[way].base == base &&
                            route_set[way].key == memo_key) {
                            route_found = &route_set[way];
                        }
                    }
                    if (route_found) {
                        const BufferRouteMemo e = *route_found;
                        const u64 below = SnapshotBelow();
                        if (e.epoch != memo_epoch) {
                            lookup_time.Set(Native::LockTime::BufStale);
                            Native::LockTime::NoteLookup(Native::LockTime::RouteStaleEpoch);
                        } else if (((e.flags & RouteMenus) != 0) != (below != 0) ||
                                   ((e.flags & RouteCopy) != 0) !=
                                       (e.size > below && e.size <= SmallBufferCopyBytes() &&
                                        !GpuWroteLately(frame, base, e.size))) {
                            lookup_time.Set(Native::LockTime::BufStale);
                            Native::LockTime::NoteLookup(Native::LockTime::RouteStaleCopy);
                        } else if (BufferRouteCheckDue()) {
                            lookup_time.Set(Native::LockTime::RouteChecked);
                            route_checking = true;
                            route_check = e;
                        } else {
                            g_bind_hash = stage.pgm_hash; // DIAG-SGT-003
                            if (vsharp.GetStride() == 144) {
                                b.diag_records = base; // DIAG-214 (diagnosis)
                            }
                            if (e.flags & RouteNote) {
                                if (HitRunOpen()) HitShared(2); // FEAT-SGT-079 (HITS): the learning's books
                                Shader::DirectLearning::NoteWouldReadInPlace(stage.pgm_hash, buffer_index);
                            }
                            std::optional<std::pair<vk::Buffer, u64>> found;
                            {
                                Native::LockTime::LookupClock guest_time{Native::LockTime::BufGuestCall};
                                found = GuestBuffer(base, e.size, false, (e.flags & RouteMirror) != 0,
                                                    (e.flags & RouteCopy) != 0);
                            }
                            if (found) {
                                const u64 aligned = Common::AlignDown(found->second, alignment);
                                const u64 adjust = found->second - aligned;
                                b.push.AddOffset(binding.buffer, static_cast<u32>(adjust));
                                info = {found->first, aligned, e.size + adjust};
                                Native::LockTime::NoteLookup(Native::LockTime::BufGuest);
                                if (InPlaceSampled()) {
                                    in_place.Note(BoundKind(3), base, e.size); // NAT-142
                                }
                            } else if (RegionOver(base, e.size)) {
                                b.failed = true; // as the whole path below
                            }
                            lookup_time.Set(Native::LockTime::BufRouteHit);
                            memo_bound = true;
                        }
                    }
                }
            }
            if (memo_bound && memo_mixed != 0 && Native::LockTime::Timed()) {
                Native::LockTime::NoteSeen(memo_mixed | 1, frame, false); // FEAT-SGT-079 (LOCKTIME)
            }
            if (!memo_bound) {
            const bool maps_ready = !by_range || MapsReady(); // FEAT-SGT-079: before anything is looked up
            HitApply(); // FEAT-SGT-079 (HITS): the whole path is not a hit
#if !defined(NDEBUG)
            // DIAG-204 (SHADGT_PROBE_SHADER=<hash>): that program's buffers and their first bytes.
            static const u64 probe_hash = [] {
                const char* env = std::getenv("SHADGT_PROBE_SHADER");
                return env && *env ? std::strtoull(env, nullptr, 16) : 0;
            }();
            if (probe_hash != 0 && stage.pgm_hash == probe_hash) {
                static std::atomic<u32> probes{};
                if (const u32 n = probes++; n < 64) {
                    std::array<u32, 16> head{};
                    const bool read = base != 0 && Core::RytyMemory::GuardedCopy(
                        head.data(), reinterpret_cast<const void*>(base), sizeof(head));
                    LOG_WARNING(Render_Vulkan,
                                "DIAG-204: {:#x} buffer {} V# base {:#x} stride {} records {} "
                                "dfmt {} nfmt {} swizzle {} tid {}: {}",
                                stage.pgm_hash, buffer_index, base, vsharp.GetStride(),
                                vsharp.num_records, u32(vsharp.GetDataFmt()),
                                u32(vsharp.GetNumberFmt()), u32(vsharp.swizzle_enable),
                                u32(vsharp.add_tid_enable),
                                read ? fmt::format("{:08x}", fmt::join(head, " "))
                                     : std::string{"unreadable"});
                }
            }
#endif
            // FIX-031 / FIX-036 / FIX-046: V#s that are not buffers are bound empty.
            const bool impossible =
                vsharp.num_records != UINT32_MAX &&
                (sharp_size >= GpuAddressLimit || base + sharp_size > GpuAddressLimit ||
                 (sharp_size >= 1_GB && base != 0 && !r.memory->IsValidMapping(base)));
            const bool unmapped =
                !impossible && base != 0 && sharp_size != 0 && !r.IsMappedStart(base);
            const bool bindable = base != 0 && sharp_size != 0 && !impossible && !unmapped;
            u64 size = bindable ? r.memory->ClampRangeSize(base, sharp_size) : 0;
            static const bool readable_cut = [] {
                const char* env = std::getenv("SHADGT_NATIVE_READABLE_CUT");
                return !(env && env[0] == '0');
            }();
            auto* readable_direct = r.buffer_cache.GetDirectMemory();
            g_bind_hash = stage.pgm_hash; // DIAG-SGT-003
            if (bindable) size = Native::ReadableBindingSize(base, size, desc.is_written,
                readable_cut, readable_direct != nullptr,
                [&](u64 a, u64 n) { std::shared_lock lock{buffer_map_mutex}; return RegionOver(a, n) != nullptr; },
                [&](u64 a, u64 n) { return readable_direct->EnsureImported(a, n); },
                [&](u64 a, u64 n) { return Native::ReadablePrefix(reinterpret_cast<const void*>(a), n); });
            if (bindable) size = PerFrameReadCut(base, size, desc.is_written); // FIX-GT7-195
            if (bindable) size = PerFrameWriteCut(base, size, desc.is_written); // FIX-SGT-191
            if (bindable) size = ListedReadCut(base, size, desc.is_written); // FIX-GT7-196
            // PERF-SGT-284: GT7's occlusion block from video memory.
            std::optional<std::pair<vk::Buffer, u64>> grid;
            if (bindable && size != 0) grid = GridScratch(&stage, base, size);
            if (grid) {
                info = {grid->first, grid->second, size};
                b.writes_buffers |= desc.is_written;
                if (desc.is_written) {
                    SnapshotLease::MarkUnsafe(base, size, 16);
                    b.gpu_writes.emplace_back(base, size); // NAT-119
                }
            }
            if (bindable && size != 0 && !grid) {
#if !defined(NDEBUG)
                // FIX-174 (diagnosis, SHADGT_NATIVE_WATCH_BUFFER=<hex address>+<hex size>): the
                // shaders that bind a buffer over that range (the first ones, then now and then).
                static const std::pair<VAddr, VAddr> watch_buffer = [] {
                    const char* env = Common::DiagEnv("SHADGT_NATIVE_WATCH_BUFFER");
                    if (!env || !*env) {
                        return std::pair<VAddr, VAddr>{};
                    }
                    char* end = nullptr;
                    const VAddr at = std::strtoull(env, &end, 16);
                    const u64 length = end && *end == '+' ? std::strtoull(end + 1, nullptr, 16) : 1;
                    return std::pair<VAddr, VAddr>{at, at + std::max<u64>(length, 1)};
                }();
                if (watch_buffer.first != 0 && base < watch_buffer.second &&
                    base + size > watch_buffer.first) {
                    static std::atomic<u32> watch_logged{};
                    if (Sample(watch_logged)) {
                        LOG_WARNING(Render_Vulkan,
                                    "FIX-174 watch: {} shader {:#x} binds buffer {} {:#x}+{:#x} "
                                    "(frame {})",
                                    stage.sw_stage == Shader::SwStage::Compute ? "compute" : "draw",
                                    stage.pgm_hash, desc.is_written ? "write" : "read", base,
                                    size, frame);
                    }
                }
#endif
                if (vsharp.GetStride() == 144 && !desc.is_written) {
                    b.diag_records = base; // DIAG-214 (diagnosis)
                }
#if !defined(NDEBUG)
                const auto log_buffer = [&](const char* how) {
                    if (!log_watched) {
                        return;
                    }
                    std::array<u32, 4> head{};
                    const bool read = Core::RytyMemory::GuardedCopy(head.data(),
                                                        reinterpret_cast<const void*>(base),
                                                        std::min<u64>(size, sizeof(head)));
                    LOG_WARNING(Render_Vulkan,
                                "DIAG-150: frame {} native shader {:#x} use {} buffer {} {} "
                                "{:#x}+{:#x} stride {} records {:#x}: {}; memory {}",
                                frame, stage.pgm_hash, watched_bind, buffer_index,
                                desc.is_written ? "write" : "read", base, size, vsharp.GetStride(),
                                vsharp.num_records, how,
                                read ? fmt::format("{:08x} {:08x} {:08x} {:08x}", head[0], head[1],
                                                   head[2], head[3])
                                     : std::string{"unreadable"});
                };
#else
                constexpr auto log_buffer = [](const char*) {};
#endif
                // This known shader's 12-byte arguments are CPU command parameters. Freeze
                // them once for both the shader fallback and transfer path; GPU-backed
                // arguments retain the normal shader path and are never read as CPU values.
                const bool freeze_fill_args = stage.pgm_hash == 0x8aa6e00c &&
                    !desc.is_written && size >= 12 &&
                    (size == 12 || size == 16 ||
                     desc.post_op == Shader::SharpFetchPostOp::ReadConstPointer) &&
                    !RegionOver(base, 12);
                // 1848e4ed: keep bounded, read-only storage in a reusable device-local
                // mirror. The first direct view avoids a cross-piece gather while warming it.
                static const u64 mirror_storage = [] {
                    const char* env = std::getenv("SHADGT_NATIVE_MIRROR_STORAGE");
                    if (!env || !*env) return u64{64} * 1_MB;
                    char* end = nullptr;
                    const auto mb = std::strtoull(env, &end, 10);
                    if (*env == '-' || end == env || *end || mb > 4096) return u64{64} * 1_MB;
                    return u64{mb} * 1_MB;
                }();
                // PERF-SGT-462: a small read-only buffer no GPU work touched lately is copied
                // when recorded, as below the menus' limit: no mirror, no read in place.
                const u64 menu_below = SnapshotBelow();
                const bool copy_small = !desc.is_written && size > menu_below &&
                    size <= small_copy_bytes && !GpuWroteLately(frame, base, size);
                const u64 snapshot_below = copy_small ? size : menu_below;
                const bool mirrored_read = !freeze_fill_args && !desc.is_written &&
                    size <= mirror_storage && size > snapshot_below &&
                    vsharp.num_records != UINT32_MAX;
                bool mirror_bound = mirrored_read;
                std::optional<std::pair<vk::Buffer, u64>> in_view;
#if !defined(NDEBUG)
                const auto note_path = [&](u32 slot) { // DIAG-GTS-456
                    std::scoped_lock lock{g_barrier_stats_mutex};
                    auto& c = g_stage_buffer_paths[std::min<u32>(u32(stage.sw_stage), 7)];
                    ++c[slot];
                    c[slot + 1] += size;
                };
#endif
                if (mirrored_read && !RegionOver(base, size) && !MirrorHolding(base, size)) {
#if !defined(NDEBUG)
                    note_path(4); // first use: mirror made, this bind reads a direct view
#endif
                    std::ignore = MirrorBuffer(base, size);
                    memo_mirror_try = true;
                    mirror_bound = false;
                    if (direct && direct->EnsureImported(base, size)) {
                        if (const auto view = direct->FindBuffer(base, size)) {
                            in_view = std::pair{view->first->Handle(), view->second};
                            Ctx().last_bound = Bound::InPlace;
                            if (BindSplitDiagOn()) { // DIAG-SGT-003
                                NoteBindSplit(base, size, BindInPlaceRead, frame, stage.pgm_hash);
                            }
                        }
                    }
                }
#if !defined(NDEBUG)
                if (mirror_bound) note_path(2); // DIAG-GTS-456: bound from the mirror
#endif
                // PERF-SGT-257: a slot translated without the direct path (PERF-GTS-479's learned
                // flag, or SHADGT_FRAGMENT_IN_PLACE) is read in place through its storage descriptor
                // where the page table would have read it: the imported view holding the range,
                // else one span alias over it (FIX-SGT-014). Without this it fell to GuestBuffer,
                // which copies a range no single view holds (FIX-SGT-202's 59 -> 18 fps).
                if (!freeze_fill_args && !mirror_bound && !in_view && readable_direct &&
                    desc.IsDirectCandidate() && desc.NoDirect() &&
                    !(descriptor_postprocess && !desc.is_written) && size < (u64{1} << 32) &&
                    size > snapshot_below && !RegionOver(base, size) &&
                    readable_direct->EnsureImported(base, size)) {
                    auto view = readable_direct->FindBuffer(base, size);
#ifdef SHADGT_DIAGNOSTICS
                    const bool single = view.has_value();
#endif
                    // Without span aliases two thirds of GT Sport's such reads were copied
                    // (about 4 fps in a race).
                    if (!view) {
                        view = readable_direct->FindOrImportSpan(base, size);
                    }
                    if (view) {
                        in_view = std::pair{view->first->Handle(), view->second};
                        Ctx().last_bound = Bound::InPlace;
                    }
#ifdef SHADGT_DIAGNOSTICS
                    NoteNoDirectBind(stage.sw_stage, single ? 0 : view ? 1 : 2, size);
#endif
                }
                // PERF-GTS-479: a slot learned off that would read in place here is learned back.
                // Not gated on RegionOver: the region over such a buffer is the one its copy made
                // (and it kept the other shaders' direct reads off the range too).
                if (desc.IsDirectCandidate() && desc.NoDirect() && !freeze_fill_args &&
                    !mirror_bound && !in_view && direct &&
                    !(descriptor_postprocess && !desc.is_written) && size < (u64{1} << 32) &&
                    (desc.is_written || size > snapshot_below)) {
                    Shader::DirectLearning::NoteWouldReadInPlace(stage.pgm_hash, buffer_index);
                    route_note = true; // FEAT-SGT-079 (BUFMEMO): a route hit tells it too
                }
                // FEAT-SGT-079 (BUFMEMO): what GuestBuffer is asked, for the route memo.
                const auto guest_buffer = [&] {
                    route_called = true;
                    route_size = size;
                    route_mirror = mirror_bound;
                    route_copy = copy_small;
                    Native::LockTime::LookupClock guest_time{Native::LockTime::BufGuestCall}; // (LOCKTIME)
                    return GuestBuffer(base, size, desc.is_written, mirror_bound, copy_small);
                };
                if (!freeze_fill_args && !mirror_bound && !in_view && direct &&
                    !(descriptor_postprocess && !desc.is_written) &&
                    desc.IsDirectEligible() && size < (u64{1} << 32) &&
                    (desc.is_written || size > snapshot_below) && // FIX-170
                    !RegionOver(base, size) && direct->EnsureImported(base, size)) {
                    // D3: read in place through the page table; nothing bound.
                    direct_entries[buffer_index] = {u32(base), u32(base >> 32), u32(size), 1u};
                    Native::LockTime::NoteLookup(Native::LockTime::BufDirect); // FEAT-SGT-079 (LOCKTIME)
                    bound_how = 1;
                    if (desc.is_written) {
                        NoteGpuWrite(frame, base, size); // PERF-SGT-247
                        DropGathers(base, size);         // FIX-SGT-282
                    }
                    if (BindSplitDiagOn()) { // DIAG-SGT-003
                        NoteBindSplit(base, size, desc.is_written ? BindDirectWrite : BindDirectRead,
                                      frame, stage.pgm_hash);
                    }
                    // PERF-SGT-247: GT7 (races too) when nothing wrote the prefix lately.
                    const bool prefix_snapshot = SnapshotBelow() >= 4_KB ||
                        (ComputePrefixSnapshotOn() && !desc.is_written &&
                         stage.hw_stage == Shader::HwStage::Compute && size >= 4_KB &&
                         desc.post_op == Shader::SharpFetchPostOp::ReadConstPointer &&
                         !GpuWroteLately(frame, base, 4_KB));
                    if (prefix_snapshot && stage.hw_stage == Shader::HwStage::Compute &&
                        size >= 4_KB &&
                        desc.post_op == Shader::SharpFetchPostOp::ReadConstPointer) {
                        constexpr u64 PrefixSize = 4_KB;
                        const auto [source, offset] = SnapshotRange(base, PrefixSize).value();
                        // PERF-GTS-461: the dispatch reads the snapshot where it lies in the
                        // list's upload memory (storage-aligned, kept until the list retires),
                        // instead of a device-local copy made for it. Each copy came with a
                        // transfer->compute barrier and ended rendering: ~170 GPU drains a frame
                        // in GT Sport's garage. SHADGT_COMPUTE_PREFIX_COPY=1: copy, as before.
                        static const bool prefix_copy = [] {
                            const char* env = std::getenv("SHADGT_COMPUTE_PREFIX_COPY");
                            return env && env[0] == '1';
                        }();
                        if (!prefix_copy) {
                            info = {source, offset, PrefixSize};
                            direct_entries[buffer_index][3] = u32(PrefixSize);
                        }
                        auto prefix = !prefix_copy ? nullptr : device->CreateBuffer({
                            .size = PrefixSize,
                            .usage = Native::Rhi::BufferUsageStorage |
                                     Native::Rhi::BufferUsageTransferDst,
                            .memory = Native::Rhi::MemoryKind::DeviceLocal,
                            .name = "native scalar prefix"});
                        if (prefix) {
                            EndRendering();
                            const vk::Buffer target{Handle<VkBuffer_T>(prefix->NativeHandle())};
                            // PERF-GTS-453: no resource_recording_serial bump. The copy writes a
                            // buffer made for this dispatch, and the transfer->compute barrier
                            // below orders it; the bump only made RunNeedsBarrier add a full
                            // barrier before every such dispatch (GT Sport's cube-map filter
                            // 0xd0af5a54, ~144 dispatches a frame in the garage, never overlapped).
                            Ctx().stream.cmd.copyBuffer(source, target,
                                vk::BufferCopy{.srcOffset = offset, .dstOffset = 0,
                                               .size = PrefixSize});
                            Ctx().stream.list->Barrier(Native::Rhi::ScopeTransfer,
                                                 Native::Rhi::ScopeCompute);
                            info = {target, 0, PrefixSize};
                            direct_entries[buffer_index][3] = u32(PrefixSize);
                            Ctx().stream.keep.push_back(std::move(prefix));
                        }
                    }
                    // Bounded zero-copy scalar prefix: alias an existing imported view.
                    // No gather, snapshot or new buffer allocation; out-of-prefix reads
                    // retain the existing direct translation and its full bounds.
                    static const bool prefix_descriptor = [&] {
                        const char* env = std::getenv("SHADGT_COMPUTE_PREFIX_DESCRIPTOR");
                        return env && *env ? env[0] == '1' : r.instance.GetVendorID() == 0x1002;
                    }();
                    if (prefix_descriptor && stage.sw_stage == Shader::SwStage::Compute &&
                        stage.pgm_hash == 0xd0af5a54 && !desc.is_written && size >= 4_KB &&
                        direct_entries[buffer_index][3] == 1u &&
                        desc.post_op == Shader::SharpFetchPostOp::ReadConstPointer) {
                        constexpr u64 PrefixSize = 4_KB;
                        if (const auto found = direct->FindBuffer(base, PrefixSize)) {
                            const u64 aligned = Common::AlignDown(found->second, alignment);
                            const u64 adjust = found->second - aligned;
                            b.push.AddOffset(binding.buffer, static_cast<u32>(adjust));
                            info = {found->first->Handle(), aligned, PrefixSize + adjust};
                            direct_entries[buffer_index][3] = u32(PrefixSize);
                        }
                    }
                    if (InPlaceSampled()) {
                        in_place.Note(2, base, size); // NAT-142
                    }
#if !defined(NDEBUG)
                    {
                        // DIAG-GTS-456: read in place over the page table, by stage.
                        std::scoped_lock lock{g_barrier_stats_mutex};
                        auto& c = g_stage_buffer_paths[std::min<u32>(u32(stage.sw_stage), 7)];
                        ++c[0];
                        c[1] += size;
                        if (desc.is_written) ++c[6];
                        if (mirrored_read) ++c[7];
                    }
#endif
                    log_buffer("in place through the page table (D3)");
                } else if (const auto found = freeze_fill_args
                                                  ? SnapshotRange(base, 12)
                                                  : (in_view ? in_view : guest_buffer())) {
                    log_buffer(Ctx().last_bound == Bound::Region   ? "region"
                               : Ctx().last_bound == Bound::Mirror ? "mirror"
                                                             : "in place");
                    // A transfer fill may only use the exact CPU-owned argument snapshot
                    // already bound to this dispatch, never a later read of guest memory.
                    if (stage.pgm_hash == 0x8aa6e00c && !desc.is_written && size >= 12) {
                        for (const auto& chunk : Ctx().stream.chunks) {
                            if (chunk.buffer->Mapped() &&
                                vk::Buffer{Handle<VkBuffer_T>(chunk.buffer->NativeHandle())} ==
                                    found->first && found->second <= chunk.buffer->Size() &&
                                12 <= chunk.buffer->Size() - found->second) {
                                std::array<u32, 3> words{};
                                std::memcpy(words.data(), chunk.buffer->Mapped() + found->second,
                                            sizeof(words));
                                b.fill_arguments_snapshot = words;
                                break;
                            }
                        }
                    }
                    if (watched && Ctx().last_bound == Bound::Region && !desc.is_written) {
                        CompareRegion(base, size, vsharp.GetStride(), found->first, found->second,
                                      stage.pgm_hash); // DIAG-211 (diagnosis)
                    }
                    const u64 aligned = Common::AlignDown(found->second, alignment);
                    const u64 adjust = found->second - aligned;
                    b.push.AddOffset(binding.buffer, static_cast<u32>(adjust));
                    const u64 bound_size = freeze_fill_args ? 12 : size;
                    memo_in_view = in_view.has_value();
                    Native::LockTime::NoteLookup(memo_in_view ? Native::LockTime::BufView : Native::LockTime::BufGuest); // FEAT-SGT-079 (LOCKTIME)
                    bound_how = memo_in_view ? 2 : 3;
                    route_bound = route_called && !memo_in_view && !freeze_fill_args; // FEAT-SGT-079 (BUFMEMO)
                    memo_adjust = static_cast<u32>(adjust);
                    info = {found->first, aligned, bound_size + adjust};
                    b.writes_buffers |= desc.is_written;
                    if (InPlaceSampled()) {
                        in_place.Note(BoundKind(desc.is_written ? 4 : 3), base, size); // NAT-142
                    }
                    if (desc.is_written) {
                        SnapshotLease::MarkUnsafe(base, size, 16);
                        b.gpu_writes.emplace_back(base, size); // NAT-119
                    }
                } else if (RegionOver(base, size)) {
                    // A failed overlapping merge cannot fall back to a null descriptor:
                    // the work must not read stale guest bytes or silently drop its writes.
                    b.failed = true;
                }
            }
            if (memo_set) {
                if (memo_one_way && !memo_hit) ++retained.counts[45]; // FEAT-SGT-083: the full path ran
                if (memo_hit && !(memo_in_view && memo_found->info.buffer == info.buffer &&
                                  memo_found->info.offset == info.offset &&
                                  memo_found->info.range == info.range &&
                                  memo_found->adjust == memo_adjust)) {
                    static std::atomic<u32> logged{};
                    if (Sample(logged)) {
                        LOG_ERROR(Render_Vulkan,
                                  "PERF-SGT-457 check: shader {:#x} buffer {:#x}+{:#x} key {:#x} "
                                  "in view {} offset {:#x} range {:#x} adjust {}, remembered "
                                  "{:#x} {:#x} {} (frame {})",
                                  stage.pgm_hash, base, sharp_size, memo_key & 0xff, memo_in_view,
                                  u64(info.offset), u64(info.range), memo_adjust,
                                  u64(memo_found->info.offset), u64(memo_found->info.range),
                                  memo_found->adjust, frame);
                    }
                }
                if (verify_vouched) { // FEAT-SGT-084
                Native::MemoCount(Native::MemoVerified);
                const bool same = memo_in_view && info.buffer == verify_memo.info.buffer &&
                                  info.offset == verify_memo.info.offset &&
                                  info.range == verify_memo.info.range && memo_adjust == verify_memo.adjust;
                if (!same) {
                    Native::MemoCount(Native::MemoVerifyDiffered);
                    static std::atomic<u32> logged{};
                    if (logged.fetch_add(1) < 16) {
                        LOG_WARNING(Render_Vulkan,
                                    "FEAT-SGT-084: buffer {:#x}+{:#x} vouched for by range bound at "
                                    "{:#x}+{:#x}/{:#x} adjust {}, the full path at {:#x}+{:#x}/{:#x} "
                                    "adjust {} (in view {})",
                                    base, sharp_size, u64(VkBuffer(verify_memo.info.buffer)),
                                    verify_memo.info.offset, verify_memo.info.range, verify_memo.adjust,
                                    u64(VkBuffer(info.buffer)), info.offset, info.range, memo_adjust,
                                    memo_in_view);
                    }
                }
            } else if (memo_set && !memo_found && memo_in_view) {
                Native::MemoCount(Native::MemoBufNoneInView);
            }
            if (memo_in_view && memo_epoch == binding_epoch() && memo_cut == binding_cut()) {
                    BufferBindMemo* into = memo_found;
                    if (!into && memo_one_way) {
                        into = memo_set;
                    }
                    if (!into) {
                        // An empty way, else the one not used for longer, else either.
                        const u32 f0 = memo_set[0].frame_try & 0x7fffffffu;
                        const u32 f1 = memo_set[1].frame_try & 0x7fffffffu;
                        into = &memo_set[memo_set[0].base == 0 ? 0 : memo_set[1].base == 0 ? 1
                                         : f0 != f1 ? (f0 < f1 ? 0 : 1) : (base >> 6) & 1];
                        if (into->base != 0 && into->epoch == memo_epoch && into->cut == memo_cut) {
                            Native::LockTime::NoteLookup(Native::LockTime::ViewEvictLive); // FEAT-SGT-079 (LOCKTIME)
                        }
                    }
                    // (FEAT-SGT-079: see RangeEpoch)
                    const u64 kept_epoch = by_range && !(maps_ready && RangeSettled()) ? 0 : memo_epoch;
                    *into = {base, memo_key, kept_epoch, memo_cut, info, memo_adjust,
                             memo_frame | (memo_mirror_try ? 0x80000000u : 0u)};
                    if (memo_one_way && shared_buffer_set) {
                        // FEAT-SGT-083 (M3): the other draws' answer too (a way as below).
                        const u32 f0 = shared_buffer_set[0].frame_try & 0x7fffffffu;
                        const u32 f1 = shared_buffer_set[1].frame_try & 0x7fffffffu;
                        BufferBindMemo* const way =
                            shared_buffer_set[0].base == base && shared_buffer_set[0].key == memo_key ? &shared_buffer_set[0]
                            : shared_buffer_set[1].base == base && shared_buffer_set[1].key == memo_key ? &shared_buffer_set[1]
                            : &shared_buffer_set[shared_buffer_set[0].base == 0 ? 0 : shared_buffer_set[1].base == 0 ? 1
                                                 : f0 != f1 ? (f0 < f1 ? 0 : 1) : (base >> 6) & 1];
                        *way = *into;
                    }
                } else if (memo_found) {
                    *memo_found = {}; // bound another way now
                }
                // FEAT-SGT-079 (BUFMEMO): the route remembered (a hit run the whole way compared
                // first). Not when the whole path asked for a mirror itself (it does that once a frame
                // at most, through its candidates) or bound otherwise than through GuestBuffer.
                const bool route_keep = route_bound && !memo_mirror_try && route_size < (u64{1} << 32);
                if (route_checking) {
                    const u32 want = (route_mirror ? RouteMirror : 0u) | (route_copy ? RouteCopy : 0u) |
                                     (route_note ? RouteNote : 0u);
                    const u32 had = route_check.flags & (RouteMirror | RouteCopy | RouteNote);
                    const bool same = route_keep && route_size == route_check.size && want == had;
                    BufferRouteChecked(same);
                    if (!same) {
                        static std::atomic<u32> logged{};
                        if (Sample(logged)) {
                            LOG_ERROR(Render_Vulkan,
                                      "FEAT-SGT-079 (BUFMEMO) check: shader {:#x} buffer {:#x}+{:#x} key "
                                      "{:#x}: the whole path {} size {:#x} flags {:#x} (mirror asked {}, "
                                      "bound how {}), remembered size {:#x} flags {:#x} (frame {})",
                                      stage.pgm_hash, base, sharp_size, memo_key & 0xff,
                                      route_called ? "asked GuestBuffer" : "did not ask GuestBuffer",
                                      route_size, want, memo_mirror_try, bound_how, route_check.size,
                                      had, frame);
                        }
                    }
                }
                if (route_set && route_keep) {
                    const u64 below = SnapshotBelow();
                    BufferRouteMemo* into = route_found;
                    if (!into) {
                        // An empty or out-of-date way, else the one stored before the other.
                        const auto free = [&](const BufferRouteMemo& m) {
                            return !(m.flags & RouteValid) || m.epoch != memo_epoch;
                        };
                        into = &route_set[free(route_set[0]) ? 0 : free(route_set[1]) ? 1
                                          : (route_set[0].flags & RouteNewer) ? 1 : 0];
                        if (!free(*into)) {
                            Native::LockTime::NoteLookup(Native::LockTime::RouteEvictLive); // (LOCKTIME)
                        }
                    }
                    for (u32 way = 0; way < 2; ++way) route_set[way].flags &= ~u32{RouteNewer};
                    *into = {base, memo_key, memo_epoch, static_cast<u32>(route_size),
                             RouteValid | RouteNewer | (route_mirror ? RouteMirror : 0u) |
                                 (route_copy ? RouteCopy : 0u) | (route_note ? RouteNote : 0u) |
                                 (below != 0 ? RouteMenus : 0u)};
                    Native::LockTime::NoteLookup(Native::LockTime::RouteStored); // (LOCKTIME)
                } else if (route_set) {
                    if (route_bound) {
                        Native::LockTime::NoteLookup(Native::LockTime::RouteNoStore); // (LOCKTIME)
                    }
                    if (route_found) *route_found = {}; // bound another way now
                }
                // FEAT-SGT-079 (LOCKTIME): the lookups that found no entry, by how they were bound
                // and whether the same one was looked up before; every eligible one is noted (hits
                // above).
                if (Native::LockTime::Timed()) {
                    namespace L = Native::LockTime;
                    const bool no_entry = !memo_found && !route_found;
                    const L::Lookup seen = L::NoteSeen(memo_mixed | 1, frame, no_entry);
                    if (no_entry) {
                        L::NoteLookup(seen);
                        L::NoteLookup(bound_how == 1   ? L::NoEntryDirect
                                      : bound_how == 2 ? L::NoEntryView
                                      : bound_how != 3 ? L::NoEntryNone
                                      : route_copy     ? L::NoEntryCopy
                                      : route_mirror   ? L::NoEntryMirror
                                                       : L::NoEntryGuest);
                        if (ListedInPlace(base, 1)) L::NoteLookup(L::NoEntryPerFrame);
                    }
                }
            }
            } // PERF-SGT-457
        }
        if(SceneTrace::Id())r.FrameDumpEvent(fmt::format("scene-buffer id={} stage={} program={:#x} binding={} descriptor={} special={} written={} handle={:#x} offset={} range={} direct={}",SceneTrace::Id(),u32(stage.sw_stage),stage.pgm_hash,binding.unified,buffer_index,desc.IsSpecial(),desc.is_written,reinterpret_cast<u64>(static_cast<VkBuffer>(info.buffer)),info.offset,info.range,stage.uses_direct));
        if (bindless) {
            // FEAT-SGT-082: where PushBindless finds this buffer.
            std::array<u32, 4> row{};
            if (direct && buffer_index < direct_entries.size() && direct_entries[buffer_index][3] != 0) {
                row = direct_entries[buffer_index];
                row[3] = 1; // the whole range in place (a prefix snapshot is not used)
            } else if (info.buffer) {
                // Mode 3: a heap descriptor (the shader indexes the heap's buffer array); mode 2,
                // a device address (BindlessAddressRow).
                row = Shader::BindlessBoundRow(
                    stage, desc,
                    binding.buffer < b.push.buf_offsets.size() ? b.push.buf_offsets[binding.buffer] : 0u);
            } else if (desc.buffer_type == Shader::BufferType::Flatbuf &&
                       Shader::BindlessAddressRow(stage, desc)) {
                b.failed = true; // PERF-SGT-478: read unchecked, so never without memory
            }
            if (b.direct_tables) TableBuffer(b, table_set, row, info); // FEAT-SGT-085
            if (!b.TablesOnly()) b.bindless_rows.push_back(row);
        }
        if (!info.buffer && !desc.IsSpecial() && BookKept()) [[unlikely]] { // FEAT-SGT-079 (free18): written or read only
            NoteNullStorage(false, desc.is_written ? 1u : 0u, stage.pgm_hash, u32(stage.sw_stage), binding.unified,
                            bind_base, bind_size);
        }
        b.buffers.push_back(info);
        if (b.TablesOnly()) {
            ++binding.unified;
        } else {
            b.write_sets.push_back(u8(table_set)); // SHD-002
            b.AppendStorageWrite(binding.unified++, in_place_storage_writes);
        }
        ++binding.buffer;
    }
    (void)compute;
}

size_t NativeRenderer::TextureMemoSlot(const std::array<u64, 4>& raw_sharp, u32 flags) const {
    const u64 hash = NextMemoEnabled() ? MemoHash(raw_sharp.data(), raw_sharp.size(), flags)
        : XXH3_64bits_withSeed(raw_sharp.data(), sizeof(raw_sharp), flags);
    return hash & (Ctx().texture_memos.size() - 1);
}

bool NativeRenderer::QuietCheckOn() {
    // FEAT-SGT-079 (free18): on at a configured FREE of 2 or 3; SHADGT_RECORDER_B_QUIET_CHECK=0 off.
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_QUIET_CHECK");
        return BookKept() && !(env && env[0] == '0');
    }();
    return on;
}

void NativeRenderer::QuietCheck(Native::ImageEntry& entry, const VideoCore::ImageInfo& info, u64 program) {
    // Under `mutex` (a draw in its stretch without it takes it here: counted as rare work).
    Native::LockTime::FreeTake(Native::LockTime::FreeRareWork);
    quiet_checks[0].fetch_add(1, std::memory_order_relaxed);
    const bool due = entry.from_cpu && registry->UploadDue(entry);
    if (due) quiet_checks[3].fetch_add(1, std::memory_order_relaxed);
    Native::ImageEntry* found = registry->Find(info, false, frame, false);
    const bool other = found && found != &entry;
    if (other) quiet_checks[1].fetch_add(1, std::memory_order_relaxed);
    const bool drawn = other && entry.from_cpu && !found->from_cpu;
    if (drawn) quiet_checks[2].fetch_add(1, std::memory_order_relaxed);
    if (!other && !due) return;
    static std::atomic<u32> logged{0};
    if (logged.fetch_add(1, std::memory_order_relaxed) >= 8) return;
    LOG_ERROR(Render_Vulkan,
              "FEAT-SGT-079 free18 quiet hit checked: program {:#018x} picture {:#x} {}x{} ({}, made by job {}, frame "
              "{}){}{}; this job {} owner {}",
              program, entry.info.guest_address, entry.info.size.width, entry.info.size.height,
              entry.from_cpu ? "a texture of memory" : "a drawn target", entry.made_job, entry.made_frame,
              due ? ", an upload due that the hit left out" : "",
              other ? fmt::format(", a fresh lookup finds another picture: {} {}x{} made by job {}",
                                  found->from_cpu ? "a texture of memory" : "a drawn target", found->info.size.width,
                                  found->info.size.height, found->made_job)
                    : std::string{},
              ClearedMetaJob(), ThreadOwner());
}
/// PERF-SGT-456: see BindTextures.
static bool QuietTextureBinds() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_QUIET_TEXTURE_BIND");
        return !(env && env[0] == '0');
    }();
    return on;
}

bool NativeRenderer::QuietPicture(Native::ImageEntry& entry, bool ask_layers) {
    if (entry.rewrite != Native::ImageEntry::Rewrite::None || entry.stencil_clear_pending ||
        entry.sources_dirty.load(std::memory_order_relaxed)) {
        return false;
    }
    if (entry.from_cpu) {
        return !entry.needs_upload.load(std::memory_order_acquire) &&
               entry.gpu_rewritten.load(std::memory_order_relaxed) <= entry.rewrite_seen &&
               !(entry.large_layers && ask_layers && registry->LayersRewritten(entry, frame));
    }
    return !(entry.image && entry.possible_depth_twin.load(std::memory_order_acquire));
}

bool NativeRenderer::SourcesTakenLater(const Native::ImageEntry& entry) const {
    if (!Native::LockTime::Free30On()) return false; // (the job lies outside the line a bind reads)
    std::atomic_thread_fence(std::memory_order_acquire);
    const u64 cleared = entry.sources_clear_job.load(std::memory_order_relaxed);
    if (cleared == 0) return false;
    const u64 asof = SourcesAsOfJob();
    if (asof == 0 || cleared <= asof) return false;
    Native::LockTime::Count(Native::LockTime::g_free_phase.src_not_quiet);
    return true;
}

void NativeRenderer::SettlePicture(Native::ImageEntry& entry) {
    if (entry.from_cpu) registry->LayersRewritten(entry, frame);
    ApplyRewrite(entry); // NAT-120
    SyncDepthTwin(entry); // FIX-212
    if (entry.from_cpu && registry->RewrittenSmall(entry)) {
        ++stats.small_rewrites; // FIX-202
    }
    if (entry.from_cpu) {
        registry->LayersRewritten(entry, frame); // FIX-221
    }
    RefreshSources(entry); // NAT-104 (FIX-197: targets too)
}

/// PERF-GT7-006: a T# bound empty whatever else it holds (no address or no such format).
static bool EmptyTexture(const AmdGpu::Image& tsharp) {
    return tsharp.Address() == 0 || tsharp.GetDataFmt() == AmdGpu::DataFormat::FormatInvalid ||
           !magic_enum::enum_contains(tsharp.GetDataFmt()) ||
           !magic_enum::enum_contains(tsharp.GetNumberFmt());
}

/// OPT-002: how a shader reads a picture, as its memo knows it.
static u32 TextureMemoFlags(const Shader::ImageResource& image, u32 num_bindings) {
    return u32(image.is_written) | (u32(image.is_array) << 1) | (u32(image.is_depth) << 2) |
           (u32(image.mip_fallback_mode) << 3) | ((image.constant_mip_index & 0xff) << 6) |
           (num_bindings << 16) |
           (u32(image.post_op == Shader::SharpFetchPostOp::NativeCubeSampling) << 31);
}

void NativeRenderer::BindTextures(const Shader::Info& stage, const AmdGpu::Regs& regs,
                                  Shader::Backend::Bindings& binding, DrawBindings& b,
                                  PictureNote* note) {
    RetainedSlots* const retained_slots = Ctx().active_slots; // FEAT-SGT-083 (M3)
    HitRun hit_run{*this}; // FEAT-SGT-079 (HITS): the quiet hits' stamps, applied at its end
    if (!retained_slots && NextMemoEnabled() && stage.images.size() > 1 && !r.FrameDumpCollecting()) {
        // PERF-GT7-014 (C): the stage's texture memo slots are fetched into the cache first;
        // each slot's first touch was the costliest line of BindTextures (a 1.4 MB table).
        for (const auto& image_desc : stage.images) {
            const auto tsharp = image_desc.GetSharp(stage);
            if (tsharp.Address() == 0) {
                continue;
            }
            std::array<u64, 4> raw_sharp{};
            std::memcpy(raw_sharp.data(), &tsharp, sizeof(raw_sharp));
            const u32 memo_flags = TextureMemoFlags(image_desc, image_desc.NumBindings(stage));
            const char* line =
                reinterpret_cast<const char*>(&Ctx().texture_memos[TextureMemoSlot(raw_sharp, memo_flags)]);
            _mm_prefetch(line, _MM_HINT_T0);
            _mm_prefetch(line + 64, _MM_HINT_T0);
        }
    }
    if(SceneTrace::Id()) {
        std::string constants;
        for(size_t i=0;i<std::min<size_t>(stage.flattened_ud_buf.size(),128);++i)constants+=fmt::format(" {}:{:08x}",i,stage.flattened_ud_buf[i]);
        r.FrameDumpEvent(fmt::format("scene-stage id={} stage={} program={:#x} image_count={} sampler_count={} scalar_words={} captured_words={} values{}",SceneTrace::Id(),u32(stage.sw_stage),stage.pgm_hash,stage.images.size(),stage.samplers.size(),stage.flattened_ud_buf.size(),std::min<size_t>(stage.flattened_ud_buf.size(),128),constants));
    }
    // Local, F8-only Autopolis cascade-consumer trace. Never changes bindings.
    const bool trace_cascade = r.FrameDumpCollecting() &&
        stage.sw_stage == Shader::SwStage::Fragment &&
        std::ranges::any_of(stage.images, [&](const auto& image) {
            const auto address = image.GetSharp(stage).Address();
            return address == 0x100ca70000 || address == 0x2900000000 ||
                   address == 0x2920000000;
        });
    if (trace_cascade) {
        std::string values;
        for (size_t i = 0; i < std::min<size_t>(stage.flattened_ud_buf.size(), 384); ++i) {
            values += fmt::format(" {}:{:08x}@{:x}", i, stage.flattened_ud_buf[i],
                i < stage.flattened_ud_src.size() ? stage.flattened_ud_src[i] : 0);
        }
        r.FrameDumpEvent(fmt::format("cascade-reader ps {:#x} indices {} instances {}:{}",
            stage.pgm_hash, regs.num_indices, regs.num_instances.NumInstances(), values));
        for (const auto& sampler : stage.samplers) {
            const auto sharp = sampler.GetSharp(stage);
            std::array<u32, sizeof(sharp) / sizeof(u32)> words{};
            std::memcpy(words.data(), &sharp, sizeof(sharp));
            std::string raw;
            for (const auto word : words) raw += fmt::format(" {:08x}", word);
            std::array<u32,4> color{};
            const auto address = regs.ta_bc_base.Address() +
                u64(sharp.border_color_ptr.Value()) * sizeof(color);
            const bool custom = sharp.border_color_type.Value() == AmdGpu::BorderColor::Custom;
            const bool readable = custom && Core::RytyMemory::GuardedCopy(
                color.data(), reinterpret_cast<const void*>(address), sizeof(color));
            r.FrameDumpEvent(fmt::format(
                "cascade-sampler ps {:#x} compare {} lod {}..{} bias {} border {:#x} "
                "custom {} readable {} rgba {:08x}/{:08x}/{:08x}/{:08x} raw{}",
                stage.pgm_hash, sampler.is_depth, sharp.MinLod(), sharp.MaxLod(),
                sharp.LodBias(), address, custom, readable, color[0],color[1],color[2],color[3],raw));
        }
    }
#if !defined(NDEBUG)
    // DIAG-207 (SHADGT_NULL_TEXTURES=<hash>:<hex slot mask>): that program's chosen texture slots
    // are bound empty, to see which one carries a wrong colour. Recorder-side draws only.
    static const std::pair<u64, u64> null_textures = [] {
        const char* env = std::getenv("SHADGT_NULL_TEXTURES");
        if (!env || !*env) {
            return std::pair<u64, u64>{0, 0};
        }
        char* end{};
        const u64 hash = std::strtoull(env, &end, 16);
        const u64 mask = end && *end == ':' ? std::strtoull(end + 1, nullptr, 16) : ~u64{0};
        return std::pair<u64, u64>{hash, mask};
    }();
    u32 slot = 0;
#endif
    const u32 table_set = Shader::Backend::StageSet(u32(stage.sw_stage)); // FEAT-SGT-085
    for (const auto& image_desc : stage.images) {
#if !defined(NDEBUG)
        const bool null_slot = null_textures.first != 0 && stage.pgm_hash == null_textures.first &&
                               slot < 64 && ((null_textures.second >> slot) & 1);
        ++slot;
#endif
        auto tsharp = image_desc.GetSharp(stage);
        Native::LockTime::LookupClock lookup_time{Native::LockTime::TexNoMemo}; // FEAT-SGT-079 (LOCKTIME)
        HitApply(); // FEAT-SGT-079 (HITS): the wide scene's match reads the last-use stamps
        MatchExperimentalCompositionTexture(tsharp, stage, image_desc, *registry);
        {
            // DIAG-186 (diagnosis, with SHADGT_DIAG_PROGRAM_TEXTURES=<hash>): where that program's
            // small textures' descriptors were read (guest address of the T#'s first dword), and
            // whether GPU work writes there (a region), every 120 frames.
            static const u64 watched = [] {
                const char* env = Common::DiagEnv("SHADGT_DIAG_PROGRAM_TEXTURES");
                return env && *env ? u64(std::strtoull(env, nullptr, 16)) : u64{0};
            }();
            if (watched != 0 && stage.pgm_hash == watched && frame % 120 == 0 &&
                u64(tsharp.width + 1) * (tsharp.height + 1) <= 64) {
                const u32 at = image_desc.sharp_fetch.offsets[0];
                const u64 src = at < stage.flattened_ud_src.size() ? stage.flattened_ud_src[at] : 0;
                const bool region = src != 0 && RegionOver(src, 32) != nullptr;
                LOG_WARNING(Render_Vulkan, "DIAG-186: frame {} program {:#x} T# {:#x} {}x{} from "
                            "flat dword {} read at {:#x} ({}); T# {:08x} {:08x} {:08x} {:08x}",
                            frame, stage.pgm_hash, tsharp.Address(), tsharp.width + 1,
                            tsharp.height + 1, at, src,
                            src == 0 ? "user data" : region ? "in a GPU-written region" : "guest memory",
                            reinterpret_cast<const u32*>(&tsharp)[0],
                            reinterpret_cast<const u32*>(&tsharp)[1],
                            reinterpret_cast<const u32*>(&tsharp)[2],
                            reinterpret_cast<const u32*>(&tsharp)[3]);
                // DIAG-187: what wrote the descriptor there, and what the GPU holds there.
                static u32 histories = 0;
                if (src != 0 && histories < 4) {
                    ++histories;
                    PrintHistory(src, 32);
                    Region* over = RegionOver(src, 32);
                    if (over && src >= over->begin && src + 32 <= over->end &&
                        refresh_probes.size() < 64) {
                        auto buffer = device->CreateBuffer(
                            {.size = 32,
                             .usage = Native::Rhi::BufferUsageStorage |
                                      Native::Rhi::BufferUsageTransferDst,
                             .memory = Native::Rhi::MemoryKind::Readback,
                             .name = "descriptor probe"});
                        if (buffer && buffer->Mapped()) {
                            Begin();
                            GlobalBarrier();
                            Ctx().stream.cmd.copyBuffer(
                                vk::Buffer{Handle<VkBuffer_T>(over->buffer->NativeHandle())},
                                vk::Buffer{Handle<VkBuffer_T>(buffer->NativeHandle())},
                                vk::BufferCopy{.srcOffset = src - over->begin,
                                               .dstOffset = 0,
                                               .size = 32});
                            GlobalBarrier();
                            refresh_probes.push_back(
                                {std::move(buffer), r.scheduler.CurrentTick() + 1, frame,
                                 fmt::format("region words of the T# read at {:#x}", src)});
                        }
                    }
                }
            }
        }
        const bool cube_sampling = image_desc.post_op == Shader::SharpFetchPostOp::NativeCubeSampling;
        const u32 num_bindings = image_desc.NumBindings(stage);
        const u32 first = static_cast<u32>(b.images.size());
        const bool storage = image_desc.is_written;
        const bool compute_stage = stage.sw_stage == Shader::SwStage::Compute; // PERF-GT7-009
        if (compute_stage) {
            if (HitRunOpen()) {
                HitCountCompute(num_bindings); // FEAT-SGT-079 (HITS): added when applied
            } else {
                ++stats.compute_texture_lookups;
                stats.compute_texture_bindings += num_bindings;
            }
        }
        // FIX-GT7-080: which descriptor of a compute stage each picture is bound to (SameTexelKey).
        const auto note_entry = [&](const Native::ImageEntry* entry) {
            if (!compute_stage) {
                return;
            }
            const size_t index = size_t(&image_desc - stage.images.data());
            if (b.image_entries.size() <= index) {
                b.image_entries.resize(index + 1, nullptr);
            }
            b.image_entries[index] = entry;
        };
        // FEAT-SGT-085: the pictures' slots into the table (`slots`: a memo's), no write made.
        const u32 heap_kind = storage ? BindlessHeap::Storage : BindlessHeap::Sampled;
        const auto add_write = [&](const u32* slots = nullptr) {
            if (b.direct_tables) {
                TablePictures(b, table_set, heap_kind, first, slots);
                if (!b.verify_tables) {
                    binding.unified += num_bindings;
                    return;
                }
            }
            b.write_sets.push_back(u8(table_set)); // SHD-002
            b.writes.push_back(vk::WriteDescriptorSet{
                .dstSet = VK_NULL_HANDLE,
                .dstBinding = binding.unified,
                .dstArrayElement = 0,
                .descriptorCount = num_bindings,
                .descriptorType =
                    storage ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eSampledImage,
                .pImageInfo = &b.images[first],
            });
            binding.unified += num_bindings;
        };
        // FEAT-SGT-085: a memo's slots, looked up again when a handle was dropped since.
        const auto memo_slots = [&](TextureMemo& m) -> const u32* {
            if (!b.direct_tables) return nullptr;
            if (const u32 now = static_cast<u32>(b.slot_sequence); m.slot_sequence != now) {
                // FEAT-SGT-086: some handle was dropped since; the slots whose views still own
                // them hold.
                const bool made = m.slot_sequence == ~0u;
                bool all = !made && Native::KeepSlotsOn();
                for (u32 i = 0; all && i < num_bindings; ++i) {
                    all = !m.views[i] || b.heap->Owns(heap_kind, m.slots[i], u64(VkImageView(m.views[i])));
                }
                if (all) {
                    Native::MemoCount(Native::MemoSlotKept);
                } else {
                    all = true;
                    for (u32 i = 0; i < num_bindings; ++i) {
                        m.slots[i] = HeapSlot(*b.heap, u64(VkImageView(m.views[i])), heap_kind);
                        all &= m.slots[i] != 0 || !m.views[i];
                    }
                    Native::MemoCount(made ? Native::MemoSlotAgain : Native::MemoSlotMoved);
                }
                m.slot_sequence = all ? now : ~0u; // (a full heap: asked again)
            }
            return m.slots.data();
        };
        // FEAT-SGT-087: a record hears of changes over the picture's own memory only, so what was
        // looked up for it must lie within (and the picture be indexed whole).
        const auto note_memo = [&](const TextureMemo& m) {
            const auto& info = m.entry->info;
            if (m.range_begin < info.guest_address ||
                m.range_end > info.guest_address + std::max<u64>(info.guest_size, 1) ||
                info.guest_size > Native::ImageRegistry::MaxIndexedSize) {
                note->unfit = Native::MemoSetUnfitRange;
            }
        };
        // DIAG-213 (diagnosis, SHADGT_WATCH_SHADERS with SHADGT_DIAG_IMAGE_SLOTS=1): every 30th
        // frame, each image slot of a watched shader: its T# and what it was bound to.
        static const bool slot_log = Common::DiagEnv("SHADGT_DIAG_IMAGE_SLOTS") != nullptr &&
                                     Common::DiagEnv("SHADGT_WATCH_SHADERS") != nullptr;
        const bool log_slot = slot_log && frame % 30 == 0 && IsWatchedShader(stage.pgm_hash);
        // PERF-GT7-006: the slot's text is only made when it is logged (A, the reference, still
        // makes it for every slot, as before).
        const bool make_text = log_slot || !ReuseOn();
        const auto slot_text = [&](const auto& make_bound) {
            if (!make_text) {
                return;
            }
            const std::string bound = make_bound();
            if (log_slot) {
                LOG_WARNING(Render_Vulkan, "DIAG-213: frame {} program {:#x} slot {} T# {:#x} {}x{} "
                            "fmt {}/{} type {} levels {}-{} layers {}-{}{} -> {}", frame,
                            stage.pgm_hash, first, tsharp.Address(), tsharp.width + 1,
                            tsharp.height + 1, u32(tsharp.GetDataFmt()), u32(tsharp.GetNumberFmt()),
                            u32(tsharp.GetType()), u32(tsharp.base_level), u32(tsharp.last_level),
                            u32(tsharp.base_array), u32(tsharp.last_array),
                            image_desc.is_written ? " (store)" : "", bound);
            }
        };
        const auto bind_null = [&](u32 reason) {
            HitApply(); // FEAT-SGT-079 (HITS): a stand-in may be made
            if(SceneTrace::Id())r.FrameDumpEvent(fmt::format("scene-null-image id={} stage={} program={:#x} binding={} reason={} address={:#x}",SceneTrace::Id(),u32(stage.sw_stage),stage.pgm_hash,binding.unified,reason,tsharp.Address()));
            const vk::ImageView stand_in =
                image_desc.is_depth && !storage && num_bindings == 1 && !cube_sampling
                    ? DepthStandIn(image_desc.is_array, true) // FIX-GT7-133
                    : vk::ImageView{};
            for (u32 i = 0; i < num_bindings; ++i) {
                b.images.push_back({VK_NULL_HANDLE, stand_in, vk::ImageLayout::eGeneral});
            }
            NATIVE_DIAGNOSTIC(++stats.null_images);
            NATIVE_DIAGNOSTIC(++stats.null_reasons[reason]);
            // FEAT-SGT-087: an empty T# stays one; the other reasons may pass by themselves.
            if (note && reason != 0) note->unfit = Native::MemoSetUnfitNull;
            if (storage && BookKept()) { // FEAT-SGT-079 (free18): a storage image bound to nothing (written)
                NoteNullStorage(true, reason, stage.pgm_hash, u32(stage.sw_stage), binding.unified, tsharp.Address(),
                                u64(tsharp.width + 1) << 32 | u64(tsharp.height + 1));
            }
            slot_text([&] { return fmt::format("NULL (reason {})", reason); }); // DIAG-213
            add_write();
        };
#if !defined(NDEBUG)
        if (null_slot) {
            static std::atomic<u32> logged{};
            if (logged++ < 16) {
                LOG_WARNING(Render_Vulkan, "DIAG-207: {:#x} texture slot {} bound empty",
                            stage.pgm_hash, slot - 1);
            }
            bind_null(0);
            continue;
        }
#endif
        // PERF-GT7-006: an empty T# (no address or format: ~0.8 a draw in GT7) is bound empty
        // before the memo is hashed; the memo never holds one.
        if (ReuseOn() && EmptyTexture(tsharp)) {
            NATIVE_DIAGNOSTIC(++stats.texture_lookups);
            lookup_time.Set(Native::LockTime::TexNull);
            bind_null(0);
            continue;
        }
        // OPT-002: the picture and views this T# resolved to last time.
        NATIVE_DIAGNOSTIC(++stats.texture_lookups);
        TextureMemo* memo = nullptr;
        TextureMemo* shared_texture_memo = nullptr; // FEAT-SGT-083 (M3): when memo is a record's
        std::array<u64, 4> raw_sharp{};
        static_assert(sizeof(tsharp) == sizeof(raw_sharp));
        std::memcpy(raw_sharp.data(), &tsharp, sizeof(raw_sharp));
        const u32 memo_flags = TextureMemoFlags(image_desc, num_bindings);
        if (num_bindings <= 4 && stage.pgm_hash != 0xaa3822a3 && !r.FrameDumpCollecting()) {
            if (retained_slots) {
                // FEAT-SGT-083 (M3): the retained draw's own memo for this slot; when it holds
                // another T#, the shared memo's answer is taken into it (then checked as there).
                // (Sized for the whole draw in BindStages: no slot moves while bound.)
                const u32 at = Ctx().texture_cursor++;
                if (at < retained_slots->textures.size()) {
                    memo = &retained_slots->textures[at];
                    shared_texture_memo = &Ctx().texture_memos[TextureMemoSlot(raw_sharp, memo_flags)];
                    const u64 now = registry->Generation() + unmap_generation;
                    const bool same = memo->entry && memo->flags == memo_flags && memo->sharp == raw_sharp;
                    if (same && memo->Generation() == now) {
                        ++retained.counts[37]; // answered by the record as it is
                    } else {
                        // The shared memo's answer when it is this T#'s and current (or this
                        // slot held another T#): taken into the record, then checked as there.
                        const TextureMemo& shared = *shared_texture_memo;
                        if (!same || (shared.entry && shared.flags == memo_flags &&
                                      shared.sharp == raw_sharp && shared.Generation() == now)) {
                            *memo = shared;
                        }
                        ++retained.counts[38];
                    }
                } else {
                    memo = &Ctx().texture_memos[TextureMemoSlot(raw_sharp, memo_flags)];
                }
            } else {
                memo = &Ctx().texture_memos[TextureMemoSlot(raw_sharp, memo_flags)];
            }
            lookup_time.Set(Native::LockTime::TexMiss);
            // Revalidate the complete lookup/returned-image range before ever
            // dereferencing the old entry. Unmaps always invalidate it.
            if (memo->entry && memo->flags == memo_flags && memo->sharp == raw_sharp &&
                memo->Generation() != registry->Generation() + unmap_generation) {
                static const bool revalidate = [] {
                    const char* env = std::getenv("SHADGT_NATIVE_TEXTURE_REVALIDATE");
                    return !(env && env[0] == '0');
                }();
                const u64 registry_now = registry->Generation();
                const u64 unmap_now = unmap_generation.load(std::memory_order_acquire);
                const std::pair<VAddr, VAddr> range{memo->range_begin, memo->range_end};
                // FEAT-SGT-084: first the range stamps (no lock, no 256 limit); the change log
                // only for ranges they don't cover.
                const bool by_range = Native::RangeMemosOn();
                const int stamped = revalidate && by_range && memo->unmap_generation == unmap_now
                                        ? registry->UntouchedRange(memo->registry_generation,
                                                                   range.first, range.second)
                                        : -1;
                if (stamped >= 0) Native::MemoCount(stamped ? Native::MemoTexStampYes : Native::MemoTexStampNo);
                if (stamped == 1 && Native::g_range_verify.load(std::memory_order_relaxed) &&
                    registry_now - memo->registry_generation <= 256) {
                    // Verify phase: the change log must agree (it may only say no when too old).
                    Native::MemoCount(Native::MemoVerified);
                    if (!registry->Untouched(memo->registry_generation, {&range, 1})) {
                        Native::MemoCount(Native::MemoVerifyDiffered);
                        static std::atomic<u32> logged{};
                        if (logged.fetch_add(1) < 16) {
                            LOG_WARNING(Render_Vulkan,
                                        "FEAT-SGT-084: picture range {:#x}-{:#x} unchanged by the "
                                        "stamps since {}, changed by the log (now {})",
                                        range.first, range.second, memo->registry_generation,
                                        registry_now);
                        }
                    }
                }
                if (stamped == 1 ||
                    (stamped < 0 && revalidate && memo->unmap_generation == unmap_now &&
                     registry_now - memo->registry_generation <= 256 &&
                     registry->Untouched(memo->registry_generation, {&range, 1}))) {
                    if (stamped < 0) Native::MemoCount(Native::MemoTexLogYes);
                    memo->registry_generation = registry_now; // (unmap_generation is unmap_now)
                } else if (stamped < 0) {
                    Native::MemoCount(Native::MemoTexLogNo);
                }
            }
            if (memo->entry && memo->flags == memo_flags && memo->sharp == raw_sharp &&
                memo->Generation() == registry->Generation() + unmap_generation) {
                Native::MemoCount(Native::MemoTexHit); // FEAT-SGT-084
                Native::ImageEntry* entry = memo->entry;
                if (g_v1_generations.load(std::memory_order_relaxed) && Native::LockTime::Timed()) [[unlikely]] V2ClassifyHit(*entry); // FEAT-SGT-079 (views2; free30: counted only when timed)
                // PERF-SGT-456 (SHADGT_QUIET_TEXTURE_BIND=0: off): a sampled picture with nothing
                // pending. Each call of SettlePicture returns at its first test for it
                // (ApplyRewrite: no upload due, no rewrite, no stencil clear; SyncDepthTwin: a CPU
                // texture, or a drawn picture that can have no twin; RewrittenSmall: nothing
                // rewritten since seen; LayersRewritten: under 16 layers or 4 MB; RefreshSources:
                // sources clean), so none is called: 99% of 46,000 binds a frame in GT7's cockpit
                // view. A large layered texture's change check is still made, once (SettlePicture
                // makes it twice; the second finds the frame already checked).
                if (!storage) NoteSourcesRead(*entry); // FEAT-SGT-079 (free33): before the flag is read below
                // PERF-SGT-062 (commit): work queued ahead in this bind may still set one of the flags
                // when it is committed.
                const bool quiet = QuietTextureBinds() && !storage && read_clean_sources &&
                                   !Common::DiagnosticsBuilt && !Native::OrderedTiming::Enabled() &&
                                   !Ctx().commit.Pending() && QuietPicture(*entry);
                // FEAT-SGT-079 (free30): the sources flag clear for a later job's copy is not clear for this job: it
                // looks again as of its job (RefreshSources), not quiet.
                // The flag was read clear above; the fence makes a later job's take of it seen with its job. Such
                // a bind stays quiet and only its sources are looked at (below), so it adds no other work.
                bool sources_asof = false;
                if (quiet) sources_asof = SourcesTakenLater(*entry);
                if (note) {
                    note->quiet &= quiet && !sources_asof;
                    note->bound |= u64{1} << (&image_desc - stage.images.data());
                    note_memo(*memo);
                }
                lookup_time.Set(quiet ? Native::LockTime::TexQuiet : Native::LockTime::TexHitBusy);
                // FEAT-SGT-079 (free18, SHADGT_RECORDER_B_QUIET_CHECK): 1 in 4096 quiet hits (per thread) checked against a
                // fresh lookup under `mutex` (no level-1 window to compare against).
                if (quiet && QuietCheckOn()) [[unlikely]] {
                    static thread_local u32 quiet_seen = 0;
                    if ((++quiet_seen & 4095) == 0) { // rare: the check holds `mutex` to the draw's end
                        HitApply();
                        QuietCheck(*entry, VideoCore::TextureCache::ImageDesc{tsharp, image_desc}.info, stage.pgm_hash);
                    }
                }                // FEAT-SGT-079 (HITS): a quiet hit records its stamps; one with work applies the
                // records first and stamps in place, as before.
                const bool hit_record = quiet && HitRunOpen();
                if (hit_record) {
                    HitStampTexture(*entry, !storage && !entry->from_cpu && OneOffTrackOn());
                } else {
                    HitApply();
                    Native::LockTime::NoteOrdered(Native::LockTime::OrdStamp); // FEAT-SGT-079 (ordered1)
                    Native::StampUse(*entry, frame); // FEAT-SGT-079 (stamps1)
                }
#if !defined(NDEBUG)
                if (Native::WatchedTexture(entry->info.guest_address,
                                           entry->info.guest_address + 1)) {
                    WatchBind(*entry, tsharp, storage, true, stage.pgm_hash); // FIX-157
                    NoteCheckerboardRead(entry->info.guest_address, stage.pgm_hash,
                                         storage); // DIAG-GTS-509
                }
#endif
                SeqBind(*entry, tsharp, storage, stage.pgm_hash, !hit_record); // DIAG-208 (diagnosis)
                if (!quiet && !storage) {
                    SettlePicture(*entry);
                } else if (storage) {
                    ApplyRewrite(*entry); // NAT-120
                    SyncDepthTwin(*entry); // FIX-212
                    if (PartSyncOn()) {
                        RefreshSources(*entry); // FIX-210: a store counts as writing all of it
                    }
                } else if (sources_asof) {
                    RefreshSources(*entry); // FEAT-SGT-079 (free30): as of this job (the flag a later job took)
                }
                for (u32 i = 0; i < num_bindings; ++i) {
                    b.images.push_back({VK_NULL_HANDLE, memo->views[i], vk::ImageLayout::eGeneral});
                }
                (storage ? b.stored : b.sampled).push_back(entry);
                if (!storage && one_off_observer) {
                    if (hit_record) HitShared(1); // FEAT-SGT-079 (HITS): a test observer's books
                    one_off_observer->Sampled(entry->info.guest_address);
                }
                note_entry(entry);
                        slot_text([&] {
                    return fmt::format("{} {:#x} {}x{} v{} (memo)",
                                       entry->from_cpu ? "texture" : "target",
                                       entry->info.guest_address, entry->info.size.width,
                                       entry->info.size.height, entry->write_version.load());
                }); // DIAG-213
                add_write(memo_slots(*memo));
                NATIVE_DIAGNOSTIC(++stats.texture_memo_hits);
                NATIVE_DIAGNOSTIC(stats.compute_texture_hits += compute_stage ? 1 : 0);
                continue;
            }
        }
        HitApply(); // FEAT-SGT-079 (HITS): a registry lookup reads and writes the stamps
        const auto data_fmt = tsharp.GetDataFmt();
        const auto num_fmt = tsharp.GetNumberFmt();
        if (tsharp.Address() == 0 || data_fmt == AmdGpu::DataFormat::FormatInvalid ||
            !magic_enum::enum_contains(data_fmt) || !magic_enum::enum_contains(num_fmt)) {
            bind_null(0);
            continue;
        }
        if (!r.memory->IsValidGpuMapping(tsharp.Address(), 0)) {
            bind_null(1);
            continue;
        }
        if (LiverpoolToVK::TrySurfaceFormat(data_fmt, num_fmt) == vk::Format::eUndefined) {
            bind_null(2);
            continue;
        }
        if (const auto geometry_error =
                VideoCore::CheckImageDescriptorGeometry(tsharp, r.instance.GetImageLimits());
            geometry_error != VideoCore::ImageDescriptorGeometryError::None) {
            // FIX-GT7-076 (diagnosis): the first rejected sample counts, to tell a garbage T#
            // from a real 16-sample texture.
            if (geometry_error == VideoCore::ImageDescriptorGeometryError::SampleCount) {
                static std::atomic<u32> sample_rejects{0};
                if (sample_rejects.fetch_add(1, std::memory_order_relaxed) < 8) {
                    std::array<u64, 4> words{};
                    std::memcpy(words.data(), &tsharp, sizeof(words));
                    LOG_WARNING(Render_Vulkan,
                                "FIX-GT7-076: T# with {} samples bound empty, shader {:#x}, "
                                "address {:#x}, {}x{} type {} tile {} fmt {}/{}, words {:016x} "
                                "{:016x} {:016x} {:016x}",
                                tsharp.NumSamples(), stage.pgm_hash, tsharp.Address(),
                                tsharp.width + 1, tsharp.height + 1, u32(tsharp.GetType()),
                                u32(tsharp.GetTileMode()), u32(tsharp.GetDataFmt()),
                                u32(tsharp.GetNumberFmt()), words[0], words[1], words[2],
                                words[3]);
                }
            }
            bind_null(3);
            continue;
        }
        VideoCore::TextureCache::ImageDesc desc{tsharp, image_desc};
        const bool original_backing=HasImageBacking(desc.info.guest_address,desc.info.guest_size);
        const u64 original_address=desc.info.guest_address;
        const u32 original_first_mip=desc.view_info.range.base.level;
        const bool resident_view=!original_backing && !storage && !cube_sampling && num_bindings==1 &&
            image_desc.mip_fallback_mode==Shader::MipStorageFallbackMode::None &&
            RebaseResidentPrtView(desc,[&](u64 address,u64 bytes){return HasImageBacking(address,bytes);});
        if (resident_view && SceneTrace::Id()) r.FrameDumpEvent(fmt::format(
            "scene-prt-resident-view id={} program={:#x} original={:#x} first_mip={} resolved={:#x} bytes={} size={}x{} levels={}",
            SceneTrace::Id(),stage.pgm_hash,original_address,original_first_mip,desc.info.guest_address,
            desc.info.guest_size,desc.info.size.width,desc.info.size.height,desc.info.resources.levels));
        const auto trace_rejected_backing = [&](const char* failure) {
#ifdef _WIN32
            if (!SceneTrace::Id()) return;
            static thread_local u64 observed_frame=~u64{};
            static thread_local std::vector<std::pair<u64,u64>> seen;
            if (observed_frame!=frame) { observed_frame=frame; seen.clear(); }
            const std::pair<u64,u64> key{desc.info.guest_address,desc.info.guest_size};
            if (std::find(seen.begin(),seen.end(),key)!=seen.end() || seen.size()>=64) return;
            seen.push_back(key);
            const auto snapshot=SceneResidency::Observe(key.first,key.second,[](u64 address,SceneResidency::Region& region) {
                MEMORY_BASIC_INFORMATION info{};
                if (!VirtualQuery(reinterpret_cast<const void*>(address),&info,sizeof(info))) return false;
                const auto begin=reinterpret_cast<u64>(info.BaseAddress);
                if (info.RegionSize>std::numeric_limits<u64>::max()-begin) return false;
                region={begin,begin+info.RegionSize,info.State,info.Protect,info.Type};
                return true;
            });
            const auto total=SceneResidency::Cover(snapshot,key.first,key.second);
            r.FrameDumpEvent(fmt::format("scene-rejected-backing id={} failure={} program={:#x} binding={} address={:#x} bytes={} tile={} prt={} size={}x{} levels={} layers={} view_base_mip={} view_last_mip={} min_lod={} cached_image={} observed={} committed={} complete={} query_failed={} invalid={} raw={:016x}/{:016x}/{:016x}/{:016x}",
                SceneTrace::Id(),failure,stage.pgm_hash,binding.unified,key.first,key.second,
                u32(desc.info.tile_mode),AmdGpu::IsPrt(desc.info.array_mode),desc.info.size.width,desc.info.size.height,
                desc.info.resources.levels,desc.info.resources.layers,u32(tsharp.base_level),u32(tsharp.last_level),
                float(tsharp.min_lod)/256.0f,registry->HasImageAt(key.first),total.observed,total.committed,snapshot.Complete(),
                snapshot.query_failed,snapshot.invalid,raw_sharp[0],raw_sharp[1],raw_sharp[2],raw_sharp[3]));
            for (const auto& region:snapshot.regions) {
                r.FrameDumpEvent(fmt::format("scene-backing-region id={} address={:#x} begin={:#x} end={:#x} state={:#x} protect={:#x} type={:#x}",
                    SceneTrace::Id(),key.first,region.begin,region.end,region.state,region.protect,region.type));
            }
            for (u32 mip=0;mip<std::min<u32>(desc.info.resources.levels,desc.info.mips_layout.size());++mip) {
                const auto& layout=desc.info.mips_layout[mip];
                const auto coverage=SceneResidency::Cover(snapshot,key.first+layout.offset,layout.size);
                r.FrameDumpEvent(fmt::format("scene-backing-mip id={} address={:#x} mip={} offset={} bytes={} observed={} committed={} complete={}",
                    SceneTrace::Id(),key.first,mip,layout.offset,layout.size,coverage.observed,coverage.committed,coverage.complete));
            }
#endif
        };
        // A valid base address is not sufficient: stale optional descriptors can
        // span gigabytes beyond their allocation. Reject before image creation,
        // guest-memory import, staging allocation or a detiling dispatch.
        if (!original_backing && !resident_view) {
            trace_rejected_backing("span");
            static std::atomic<u32> logged{};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 32) {
                LOG_WARNING(Render_Vulkan,
                    "IMAGE-BACKING: rejected ps/vs {:#x} image {:#x}+{:#x} {}x{}x{} pitch {} "
                    "mips {} layers {} tile {} bits {}; raw {:016x} {:016x} {:016x} {:016x}",
                    stage.pgm_hash, desc.info.guest_address, desc.info.guest_size,
                    desc.info.size.width, desc.info.size.height, desc.info.size.depth,
                    desc.info.pitch, desc.info.resources.levels, desc.info.resources.layers,
                    u32(desc.info.tile_mode), desc.info.num_bits,
                    raw_sharp[0], raw_sharp[1], raw_sharp[2], raw_sharp[3]);
            }
            bind_null(4);
            continue;
        }

        // FIX-046: an image must start inside the guest address space. FIX-081: GT Sport's grass
        // shader reads garbage T#s from one slot when the texture is unused; from there only an
        // image the game already made is bound.
        if (!r.IsMappedStart(desc.info.guest_address)) {
            trace_rejected_backing("start");
            bind_null(4);
            continue;
        }
        if (stage.pgm_hash == 0xaa3822a3 && image_desc.sharp_fetch.offsets[0] == 109 &&
            !registry->HasImageAt(desc.info.guest_address)) {
            bind_null(5);
            continue;
        }
        // FIX-GT7-184: a texture that would be made now over memory with no committed page, no
        // region the GPU wrote and no picture the GPU drew is bound empty, as FIX-GT7-068 does
        // for buffers. Nothing can be read for it: its upload copied zeros for its whole size
        // (NAT-042). IsMappedStart only tells that the start is in the guest arena, and the
        // geometry check allows up to 4 GiB. GT7's pixel shader 0x2a265dff (a 720x540
        // depth-to-distance pass) declares two textures it reads in a branch that is off in
        // races; the game leaves their slots as they were, and they hold whatever was there,
        // floats among them: a T# at 0x3f80000000 (1.0f) of 1x129 with 6 mips and 0x2ac00000
        // bytes, or of 1x385 with 5 or 6 mips and 0xaa000000 or 0xaa800000 bytes, with or
        // without the PS4 Pro mode. Each time the renderer made one of those and uploaded its
        // 0.7 or 2.7 GiB of zeros, the GPU device was lost right after (RyGT-Team/rygt7 issue
        // 54, on an RTX 3070 Ti; VK_EXT_device_fault: a write to an invalid address). Which
        // write faults is not known. Smaller ones pass at a price: a 1.3 GiB one was followed
        // by a 757 ms frame on an RTX 4070. An empty slot is not a zero-filled texture in every
        // respect (alpha 0 where a format without alpha gave 1, no swizzle, sizes of 0, the
        // depth stand-in for a depth compare): that only shows to a shader that reads it. From
        // 4 MB, as FIX-GT7-068: below, the zero-filled texture costs little and stays. The test
        // runs at each bind, so a texture whose memory is mapped later, or whose range a target
        // is drawn into later, is made then. SHADGT_NATIVE_UNREADABLE_TEXTURES=0: as before.
        static const bool unreadable_textures = [] {
            const char* env = std::getenv("SHADGT_NATIVE_UNREADABLE_TEXTURES");
            return !(env && env[0] == '0');
        }();
        Native::ImageEntry* entry = nullptr;
        const auto lookup_start = registry->BeginLookup(); // FEAT-SGT-079: see KeptGeneration
        if (unreadable_textures && !storage && desc.info.guest_size >= 4_MB) {
            entry = registry->Find(desc.info, false, frame, false);
            if (!entry && NothingToRead(desc.info)) {
                static std::atomic<u32> logged{};
                if (Sample(logged)) {
                    LOG_WARNING(Render_Vulkan,
                                "FIX-GT7-184: texture {:#x}+{:#x} ({}x{}, pitch {}, {} mips, {} "
                                "layers, tile {}, {}) of shader {:#x} has no mapped page and "
                                "nothing the GPU wrote; bound empty; T# {:016x} {:016x} {:016x} "
                                "{:016x}",
                                desc.info.guest_address, desc.info.guest_size,
                                desc.info.size.width, desc.info.size.height, desc.info.pitch,
                                desc.info.resources.levels, desc.info.resources.layers,
                                u32(desc.info.tile_mode), vk::to_string(desc.info.pixel_format),
                                stage.pgm_hash, raw_sharp[0], raw_sharp[1], raw_sharp[2],
                                raw_sharp[3]);
                }
                bind_null(7);
                continue;
            }
        }
        if (!entry) {
            entry = registry->Find(desc.info, storage, frame);
        }
        if (!entry) {
            bind_null(6);
            continue;
        }
        // A sampled-only fallback must never become a writable storage image.
        if (storage && !(vk::ImageUsageFlags{entry->backend_usage} &
                         vk::ImageUsageFlagBits::eStorage)) {
            bind_null(7);
            continue;
        }
#if !defined(NDEBUG)
        if (Native::WatchedTexture(desc.info.guest_address, desc.info.guest_address + 1)) {
            WatchBind(*entry, tsharp, storage, false, stage.pgm_hash); // FIX-157 (diagnosis)
            NoteCheckerboardRead(entry->info.guest_address, stage.pgm_hash,
                                 storage); // DIAG-GTS-509
        }
#endif
        SeqBind(*entry, tsharp, storage, stage.pgm_hash); // DIAG-208 (diagnosis)
        if (!storage && entry->from_cpu) registry->LayersRewritten(*entry, frame);
        ApplyRewrite(*entry); // NAT-120 (NAT-133: textures too)
        SyncDepthTwin(*entry); // FIX-212
        if (!storage && r.FrameDumpCollecting()) {
            // FIX-152 (diagnosis): SHADGT_FRAME_DUMP_ALL_TEXTURES=1 dumps uploaded ones too.
            static const bool dump_all = [] {
                const char* env = Common::DiagEnv("SHADGT_FRAME_DUMP_ALL_TEXTURES");
                return env && env[0] == '1';
            }();
            if (VideoCore::FullFrameDump() || dump_all || !entry->from_cpu || SceneTrace::Id()) {
                auto key = Rasterizer::FrameDumpTextureKey(desc.info); // NAT-123
                if (std::ranges::find(dump_textures, key, &decltype(dump_textures)::value_type::first) ==
                    dump_textures.end()) {
                    dump_textures.emplace_back(std::move(key), entry);
                }
            }
        }
        if (!storage) {
            if (entry->from_cpu && registry->RewrittenSmall(*entry)) {
                ++stats.small_rewrites; // FIX-202
            }
            if (entry->from_cpu) {
                registry->LayersRewritten(*entry, frame); // FIX-221
            }
            // (part of the textures' time; reported apart; OPT-001: on timed draws only)
            PhaseClock sources_clock{stats.phase_ns[4]};
            NoteSourcesRead(*entry); // FEAT-SGT-079 (free33)
            RefreshSources(*entry); // NAT-104 (FIX-197: targets too)
        } else if (PartSyncOn()) {
            RefreshSources(*entry); // FIX-210: a store counts as writing all of it
        }
        const auto fallback = image_desc.mip_fallback_mode;
        for (u32 i = 0; i < num_bindings; ++i) {
            auto view_info = desc.view_info;
            if (fallback == Shader::MipStorageFallbackMode::ConstantIndex) {
                view_info.range.base.level += image_desc.constant_mip_index;
                view_info.range.extent.levels = 1;
            } else if (fallback == Shader::MipStorageFallbackMode::DynamicIndex) {
                view_info.range.base.level += i;
                view_info.range.extent.levels = 1;
            }
            const vk::ImageView view =
                View(*entry, view_info, storage ? ViewUse::Storage
                                               : cube_sampling ? ViewUse::CubeSampled
                                                           : ViewUse::Sampled);
            if(SceneTrace::Id())r.FrameDumpEvent(fmt::format("scene-image id={} stage={} program={:#x} binding={} element={} storage={} comparison={} requested={:#x} actual={:#x} format={} size={}x{} levels={} layers={} view_mip={}+{} view_layer={}+{} min_lod={} fallback={} version={} dirty={} from_cpu={}",SceneTrace::Id(),u32(stage.sw_stage),stage.pgm_hash,binding.unified,i,storage,image_desc.is_depth,desc.info.guest_address,entry->info.guest_address,u32(entry->info.pixel_format),entry->info.size.width,entry->info.size.height,entry->info.resources.levels,entry->info.resources.layers,view_info.range.base.level,view_info.range.extent.levels,view_info.range.base.layer,view_info.range.extent.layers,view_info.min_lod,u32(fallback),entry->write_version.load(),entry->needs_upload.load(),entry->from_cpu));
            if (trace_cascade) {
                r.FrameDumpEvent(fmt::format(
                    "cascade-view ps {:#x} requested {:#x} {}x{} mips {} layers {} "
                    "actual {:#x} {}x{} mips {} layers {} from-cpu {} depth {} "
                    "view mip {}+{} layer {}+{} min-lod {} comparison {} raw {:016x}/{:016x}/{:016x}/{:016x} "
                    "version {} uploads {} dirty {} kept {} tracked {} guest-modified {}",
                    stage.pgm_hash, desc.info.guest_address, desc.info.size.width, desc.info.size.height,
                    desc.info.resources.levels, desc.info.resources.layers, entry->info.guest_address,
                    entry->info.size.width, entry->info.size.height, entry->info.resources.levels,
                    entry->info.resources.layers, entry->from_cpu, bool(entry->info.props.is_depth),
                    view_info.range.base.level, view_info.range.extent.levels,
                    view_info.range.base.layer, view_info.range.extent.layers, view_info.min_lod,
                    image_desc.is_depth, raw_sharp[0],raw_sharp[1],raw_sharp[2],raw_sharp[3],
                    entry->write_version.load(),entry->total_uploads.load(),entry->needs_upload.load(),
                    entry->kept.load(),entry->guest_writes_tracked,entry->guest_modified.load()));
            }
            if (storage && !view && BookKept()) [[unlikely]] { // FEAT-SGT-079 (free18): a picture, no view
                NoteNullStorage(true, 8, stage.pgm_hash, u32(stage.sw_stage), binding.unified, entry->info.guest_address,
                                u64(entry->info.size.width) << 32 | entry->info.size.height);
            }
            b.images.push_back({VK_NULL_HANDLE, view, vk::ImageLayout::eGeneral});
        }
        if (memo) {
            // OPT-002: remembered for the next draws reading this T# the same way.
            memo->sharp = raw_sharp;
            memo->flags = memo_flags;
            memo->entry = entry;
            for (u32 i = 0; i < num_bindings; ++i) {
                memo->views[i] = b.images[first + i].imageView;
            }
            memo->registry_generation = registry->KeptGeneration(lookup_start); // FEAT-SGT-079
            memo->unmap_generation = unmap_generation.load(std::memory_order_acquire);
            memo->slot_sequence = ~0u; // FEAT-SGT-085: its slots were the old views'
            memo_slots(*memo);
            // PERF-GT7-047: what Find looked at, and the picture it answered with.
            memo->range_begin = std::min(desc.info.guest_address, entry->info.guest_address);
            memo->range_end =
                std::max(desc.info.guest_address + std::max<u64>(desc.info.guest_size, 1),
                         entry->info.guest_address + std::max<u64>(entry->info.guest_size, 1));
            Native::MemoCount(Native::MemoTexFull); // FEAT-SGT-084
            if (shared_texture_memo) {
                *shared_texture_memo = *memo; // FEAT-SGT-083 (M3): the other draws' answer too
                ++retained.counts[44];
            }
        }
        if (note) { // FEAT-SGT-087
            note->bound |= u64{1} << (&image_desc - stage.images.data());
            if (memo) note_memo(*memo);
            else note->unfit = Native::MemoSetUnfitNoMemo;
        }
        (storage ? b.stored : b.sampled).push_back(entry);
        if (!storage && one_off_observer) one_off_observer->Sampled(entry->info.guest_address);
        note_entry(entry);
        slot_text([&] {
            return fmt::format("{} {:#x} {}x{} v{}", entry->from_cpu ? "texture" : "target",
                               entry->info.guest_address, entry->info.size.width,
                               entry->info.size.height, entry->write_version.load());
        }); // DIAG-213
        add_write(memo ? memo_slots(*memo) : nullptr);
    }
    HitApply(); // FEAT-SGT-079 (HITS): samplers are not converted
    for (const auto& sampler : stage.samplers) {
        auto ssharp = ReadBindingSampler(sampler, stage, copy_literal_samplers);
        if (!ssharp.Valid() || (ssharp.border_color_type.Value() == AmdGpu::BorderColor::Custom &&
                                regs.ta_bc_base.Address() == 0)) {
            ssharp = AmdGpu::Sampler{};
        }
        if(SceneTrace::Id())r.FrameDumpEvent(fmt::format("scene-sampler id={} stage={} program={:#x} binding={} comparison={} compare_op={} min_lod={} max_lod={} original_bias={} sanitized_bias={} effective_bias={} effective_max_lod={} mip_filter={} min_filter={} mag_filter={} anisotropy={} clamp={}/{}/{} border={}",SceneTrace::Id(),u32(stage.sw_stage),stage.pgm_hash,binding.unified,sampler.is_depth,u32(ssharp.depth_compare_func.Value()),ssharp.MinLod(),ssharp.MaxLod(),sampler.GetSharp(stage).LodBias(),ssharp.LodBias(),std::min(ssharp.LodBias(),r.instance.MaxSamplerLodBias()),std::max(ssharp.MinLod(),ssharp.MaxLod()),u32(ssharp.mip_filter.Value()),u32(ssharp.xy_min_filter.Value()),u32(ssharp.xy_mag_filter.Value()),ssharp.MaxAniso(),u32(ssharp.clamp_x.Value()),u32(ssharp.clamp_y.Value()),u32(ssharp.clamp_z.Value()),u32(ssharp.border_color_type.Value())));
        // DIAG-235 (diagnosis, SHADGT_DIAG_HS_SAMPLERS=1): hull shader samplers, 40 at most.
        static const bool diag235 = Common::DiagEnv("SHADGT_DIAG_HS_SAMPLERS") != nullptr;
        static u32 diag235_lines = 0;
        if (diag235 && stage.sw_stage == Shader::SwStage::TessellationControl && diag235_lines < 40) {
            ++diag235_lines;
            LOG_WARNING(Render_Vulkan, "DIAG-235: hs {:#x} S# unnorm {} mip_filter {} xy_min {} "
                        "xy_mag {} min_lod {} max_lod {} lod_bias {}",
                        stage.pgm_hash, u32(ssharp.force_unnormalized.Value()),
                        u32(ssharp.mip_filter.Value()), u32(ssharp.xy_min_filter.Value()),
                        u32(ssharp.xy_mag_filter.Value()), ssharp.MinLod(), ssharp.MaxLod(),
                        u32(ssharp.lod_bias.Value()));
        }
        b.images.push_back({SamplerFor(ssharp, regs.ta_bc_base, sampler.is_depth,
                                       sampler.explicit_lod),
                            VK_NULL_HANDLE,
                            vk::ImageLayout::eGeneral});
        if (b.direct_tables) { // FEAT-SGT-085
            TablePictures(b, table_set, BindlessHeap::Sampler, u32(b.images.size() - 1), nullptr);
            if (!b.verify_tables) {
                ++binding.unified;
                continue;
            }
        }
        b.write_sets.push_back(u8(table_set)); // SHD-002
        b.writes.push_back(vk::WriteDescriptorSet{
            .dstSet = VK_NULL_HANDLE,
            .dstBinding = binding.unified++,
            .dstArrayElement = 0,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eSampler,
            .pImageInfo = &b.images.back(),
        });
    }
}

// FIX-GT7-133: an empty T# (address 0) sampled with a depth comparison was bound as a null
// descriptor, which reads 0 whatever the sampler says, so every comparison failed: "in shadow".
// On the console the texture unit still applies the sampler's addressing, and outside [0, 1] a
// border-clamped sampler returns its border colour. GT7's Scapes backdrop shades the ground the
// car's cascade doesn't cover with a fallback shadow map that is such an empty 1x1 T#, its matrix
// putting every point far outside, under a white-bordered, less-equal sampler: lit on the console,
// in full shadow here. All the ground around the car was about six times too dark (a pale
// rectangle where the car's cascade lit it, a dark band where the ground ended). A 1x1 depth image
// at the far depth (1.0: nothing in front, as an absent shadow map means) now stands in for such
// T#s; at 0, the strip of ground the matrix puts inside [0, 1] stayed a thin dark line across the
// road. SHADGT_NATIVE_DEPTH_STAND_IN=0: null descriptors, as before.
bool NativeRenderer::DepthStandInOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_NATIVE_DEPTH_STAND_IN");
        return !(env && env[0] == '0');
    }();
    return on;
}

vk::ImageView NativeRenderer::DepthStandIn(bool array, bool may_create) {
    if (!DepthStandInOn()) {
        return {};
    }
    const u32 i = array ? 1 : 0;
    if (const VkImageView ready = depth_stand_in_handles[i].load(std::memory_order_acquire)) {
        return vk::ImageView{ready};
    }
    if (!may_create) {
        return {};
    }
    Native::LockTime::FreeTake(Native::LockTime::FreeRareWork); // FEAT-SGT-079 (free7): made once, under `mutex`
    if (!depth_stand_in) {
        depth_stand_in = device->CreateImage({
            .dim = Native::Rhi::ImageDim::D2,
            .format = Native::Rhi::FormatFromVk(VK_FORMAT_D32_SFLOAT),
            .width = 1,
            .height = 1,
            .layers = 1,
            .mips = 1,
            .usage = Native::Rhi::ImageUsageSampled | Native::Rhi::ImageUsageTransferDst,
            .name = "native depth stand-in",
        });
        if (!depth_stand_in) {
            return {};
        }
        Stream& s = Begin();
        EndRendering();
        std::vector<u64> s5_inited; // FEAT-SGT-079 (S5)
        const bool s5 = s5_books.load(std::memory_order_relaxed) != nullptr;
        RecordInits(s, S6DepthStandIn, s5 ? &s5_inited : nullptr); // FEAT-SGT-079 (S6)
        if (s5) S5Inited(s, s5_inited);
        s.cmd.clearDepthStencilImage(
            vk::Image{Handle<VkImage_T>(depth_stand_in->NativeHandle())}, vk::ImageLayout::eGeneral,
            vk::ClearDepthStencilValue{1.0f, 0},
            vk::ImageSubresourceRange{.aspectMask = vk::ImageAspectFlagBits::eDepth,
                                      .baseMipLevel = 0,
                                      .levelCount = 1,
                                      .baseArrayLayer = 0,
                                      .layerCount = 1});
        GlobalBarrier();
        LOG_WARNING(Render_Vulkan, "FIX-GT7-133: a 1x1 depth image at 1.0 stands in for empty T#s "
                    "sampled with a depth comparison (frame {})", frame);
    }
    auto& view = depth_stand_in_views[i];
    if (!view) {
        view = device->CreateImageView(
            depth_stand_in.get(),
            Native::Rhi::ImageViewDesc{.dim = array ? Native::Rhi::ViewDim::D2Array
                                                    : Native::Rhi::ViewDim::D2,
                                       .aspect = Native::Rhi::AspectDepth});
        if (!view) {
            return {};
        }
    }
    const VkImageView handle = Handle<VkImageView_T>(view->NativeHandle());
    depth_stand_in_handles[i].store(handle, std::memory_order_release);
    return vk::ImageView{handle};
}

void NativeRenderer::EnsureAheadArena() {
    if (ahead_arena.tried) return;
    ahead_arena.tried = true;
    // PERF-GTS-377 (SHADGT_AHEAD_UPLOAD_MB, 0 = off): a race draw's constants (about 550 bytes,
    // 25 to 34 MB a second) were hashed, copied to upload memory and copied again as a
    // reference by the recorder at commit: about 1.0 us of the 8.2 us a draw costs it.
    const char* env = std::getenv("SHADGT_AHEAD_UPLOAD_MB");
    // PERF-GTS-407: 128 MB unless set (0 = off).
    const u64 megabytes = env && *env ? std::strtoull(env, nullptr, 10) : 128;
    if (megabytes == 0) return;
    const u64 capacity = std::bit_ceil(std::clamp<u64>(megabytes, 16, 1024)) << 20;
    auto buffer = device->CreateBuffer({
        .size = capacity,
        .usage = Native::Rhi::BufferUsageStorage | Native::Rhi::BufferUsageUniform |
                 Native::Rhi::BufferUsageIndex | Native::Rhi::BufferUsageVertex |
                 Native::Rhi::BufferUsageIndirect | Native::Rhi::BufferUsageTransferSrc,
        .memory = Native::Rhi::MemoryKind::Upload,
        .name = "native ahead upload",
    });
    if (!buffer || !buffer->Mapped()) {
        LOG_WARNING(Render_Vulkan, "PERF-GTS-377: no {} MB ahead upload arena", capacity >> 20);
        return;
    }
    const u64 segments = capacity >> AheadArena::SegmentBits;
    ahead_arena.busy = std::make_unique<std::atomic<u64>[]>(segments);
    for (u64 i = 0; i < segments; ++i) ahead_arena.busy[i].store(0, std::memory_order_relaxed);
    ahead_arena.capacity = capacity;
    ahead_arena.handle = vk::Buffer{Handle<VkBuffer_T>(buffer->NativeHandle())};
    u8* const mapped = buffer->Mapped();
    ahead_arena.buffer = std::move(buffer);
    ahead_arena.mapped.store(mapped, std::memory_order_release);
    LOG_INFO(Render_Vulkan, "PERF-GTS-377: job threads copy draw constants into a {} MB arena",
             capacity >> 20);
}

bool NativeRenderer::AheadAllocate(u32 size, u64& position, u8*& data) {
    auto& arena = ahead_arena;
    u8* const mapped = arena.mapped.load(std::memory_order_acquire);
    if (!mapped || size == 0 || size > (u64{1} << AheadArena::SegmentBits)) return false;
    const u64 bytes = Common::AlignUp<u64>(size, AheadArena::Align);
    const u64 capacity = arena.capacity;
    u64 pos = 0, offset = 0;
    for (u32 attempt = 0;; ++attempt) {
        // The claim first, then the look at the segments (the recorder marks a segment first
        // and then looks at the head): one of the two always sees the other.
        pos = arena.head.fetch_add(bytes, std::memory_order_seq_cst);
        offset = pos & (capacity - 1);
        if (offset + bytes <= capacity) break; // else it straddles the end: claim again
        if (attempt == 2) return false;
    }
    auto* const semaphore = r.scheduler.GetWorkSemaphore();
    u64 known = semaphore->KnownGpuTick();
    const u64 first = offset >> AheadArena::SegmentBits;
    const u64 last = (offset + bytes - 1) >> AheadArena::SegmentBits;
    const u64 lap = pos / capacity;
    bool asked = false;
    for (u64 segment = first; segment <= last; ++segment) {
        // A segment's mark is the lap and the GPU tick of the last bytes bound in it. Bytes
        // of this lap are other claims, beside this one: only an earlier lap's can lie under
        // it. (Without the lap, the draws just bound in the segment being filled refused 30
        // to 45% of the copies.)
        const u64 mark = arena.busy[segment].load(std::memory_order_seq_cst);
        if ((mark >> AheadArena::TickBits) >= lap) continue;
        const u64 tick = mark & AheadArena::TickMask;
        if (tick > known && !asked) {
            semaphore->Refresh(); // the known tick is only as new as the last question
            known = semaphore->KnownGpuTick();
            asked = true;
        }
        if (tick > known) {
            arena.refused.fetch_add(1, std::memory_order_relaxed);
            return false; // the GPU has not run what was bound there
        }
    }
    position = pos;
    data = mapped + offset;
    arena.copied.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// FEAT-SGT-079 (free2): the arena's counters (statistics): an atomic add with
// SHADGT_RECORDER_B_CONVERT=1, else today's load-then-store, counted where it is shared.
static void AheadCount(std::atomic<u64>& counter) {
    if (Native::LockTime::FreeConvert()) [[unlikely]] {
        counter.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    counter.store(counter.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    Native::LockTime::NoteFreeRead(Native::LockTime::FreeAheadCounters);
}

bool NativeRenderer::AheadCommit(u64 position, u32 size, vk::DescriptorBufferInfo& info) {
    auto& arena = ahead_arena;
    if (!arena.buffer) return false;
    const u64 bytes = Common::AlignUp<u64>(size, AheadArena::Align);
    const u64 capacity = arena.capacity;
    const u64 offset = position & (capacity - 1);
    // The list being recorded binds them: the segments wait for the GPU to run it.
    const u64 tick = r.scheduler.CurrentTick() + 1;
    NoteMark(0, tick);
    const u64 mark = ((position / capacity) << AheadArena::TickBits) |
                     (tick & AheadArena::TickMask);
    const u64 first = offset >> AheadArena::SegmentBits;
    const u64 last = (offset + bytes - 1) >> AheadArena::SegmentBits;
    for (u64 segment = first; segment <= last; ++segment) {
        auto& busy = arena.busy[segment];
        u64 seen = busy.load(std::memory_order_seq_cst);
        while (seen < mark && !busy.compare_exchange_weak(seen, mark, std::memory_order_seq_cst)) {
        }
    }
    // Claims only grow: once the head is a capacity past the position, a later claim may
    // have the same offsets.
    if (arena.head.load(std::memory_order_seq_cst) - position >= capacity) {
        AheadCount(arena.stale); // FEAT-SGT-079 (free2)
        return false;
    }
    info = vk::DescriptorBufferInfo{arena.handle, offset, size};
    AheadCount(arena.bound); // FEAT-SGT-079 (free2)
    return true;
}

static bool LongLivedSetsOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_LONG_LIVED_SETS");
        // PERF-GTS-407: on unless set to something else
        const bool enabled = (!env || !*env || env[0] == '1') && !UiHires::Enabled();
        if (enabled) Native::DeadHandles::enabled.store(true, std::memory_order_release);
        return enabled;
    }();
    return on;
}

// PERF-GTS-398 (with SHADGT_PARALLEL_RECORDING=1; SHADGT_PARALLEL_LATE_BINDINGS=0: as before): a
// draw recorded by a pass worker has its descriptor sets looked up by that worker. The
// recorder did it for every such draw (PushBindings, 9.6% of its CPU time in a race at Tokyo
// with 87% of the draws recorded by workers), and handed over the sets.
static bool LateBindingsOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_PARALLEL_LATE_BINDINGS");
        return !(env && env[0] == '0') && ParallelRecordingRequested();
    }();
    return on;
}

// PERF-SGT-020: the recorder's last looked-up buffer sizes. Emptied when handles die: the
// driver may give a new buffer of another size the same handle value.
namespace {
/// FEAT-SGT-022: bumped when handles die, so the binder thread's cache is emptied too.
std::atomic<u64> g_buffer_size_epoch{0};
struct BufferSizeCache {
    std::array<std::pair<u64, u64>, 64> entries{};
    u64 epoch = 0;
    u64 Get(vk::Buffer buffer) {
        if (const u64 now = g_buffer_size_epoch.load(std::memory_order_acquire); now != epoch) {
            entries.fill({});
            epoch = now;
        }
        const u64 handle = u64(VkBuffer(buffer));
        auto& entry = entries[((handle >> 4) ^ (handle >> 11)) & 63];
        if (entry.first != handle) {
            entry = {handle, Native::BufferSizes::Find(handle)};
        }
        return entry.second;
    }
};
thread_local BufferSizeCache t_buffer_sizes;

/// The range a buffer bound with a dynamic offset is written with: the next power of two
/// (256 bytes or more) when the buffer still holds it from `offset`, or the range itself.
u64 BucketRange(vk::Buffer buffer, u64 offset, u64 range) {
    const u64 bucket = std::bit_ceil(std::max<u64>(range, 256));
    if (bucket == range || bucket > (u64{1} << 30)) return range;
    return offset + bucket <= t_buffer_sizes.Get(buffer) ? bucket : range;
}
} // namespace

// FEAT-SGT-079 (free14): a kept set's key holds the handles of the writes it was made from, which
// are the draw's writes now: those are checked as a write would be (recorded only: nothing is
// replayed for a set bound again).
template <class Writes>
void NativeRenderer::CheckKeptSet(const Writes& writes, const char* path) {
    if (!CmdBuf::handle_check.load(std::memory_order_relaxed) || writes.empty()) return;
    HandlePath handle_path{path};
    CmdBuf::CheckWrites(writes.data(), static_cast<u32>(writes.size()), 0);
}

void NativeRenderer::LongSetsUpkeep() {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::LongSetsUpkeep}; // DIAG-SGT-023
    if (!LongLivedSetsOn()) return;
    static thread_local std::vector<u64> dead;
    const bool some = Native::DeadHandles::Take(dead);
    if (some) g_buffer_size_epoch.fetch_add(1, std::memory_order_release); // PERF-SGT-020
    if (skip_empty_long_sets_upkeep && !some && !long_sets_over_limit.load(std::memory_order_acquire)) {
        return;
    }
    Native::LockTime::NoteFreeRead(Native::LockTime::FreeLongSetsWork); // FEAT-SGT-079 (free1)
    std::unique_lock<std::mutex> lock{long_sets_mutex, std::defer_lock};
    if (ParallelRecordingRequested() || AnyBinder()) lock.lock(); // FEAT-SGT-022: the binder's too
    Native::LockTime::LeafHold leaf_hold_long{Native::LockTime::LeafLongSets}; // FEAT-SGT-079 (free26)
    if (!lock.owns_lock()) leaf_hold_long.Leave();
    if (some) DropLongSets(dead);
    if (long_sets.entries.Size() > LongSetLimit || long_sets.unused_sets > 20000) FlushLongSets();
    if (skip_empty_long_sets_upkeep) long_sets_over_limit.store(false, std::memory_order_release);
}

bool NativeRenderer::CanBindLate(const Pipeline& pipeline, DrawBindings& b) {
    if (Common::BindlessOn()) return false; // FEAT-SGT-082: no sets
    if (!LateBindingsOn() || !LongLivedSetsOn() || b.writes.empty()) return false;
    if (!b.groups_ready) b.PrepareWriteGroups();
    if (b.key_layout != pipeline.GetLayout()) b.PrepareDescriptorKeys(pipeline);
    u32 offsets = 0;
    bool any = false;
    for (u32 index = 0; index < b.grouped_writes.size(); ++index) {
        if (b.grouped_writes[index].empty() || index == pipeline.PushSet()) continue;
        const u32 dynamic = pipeline.DynamicBuffers(index);
        if (dynamic == 0 || !b.descriptor_keys[index].cacheable || !pipeline.SetLayout(index)) {
            return false; // a set of the list's own cache: the recorder's
        }
        offsets += dynamic;
        any = true;
    }
    return any && offsets <= 128;
}

void NativeRenderer::BindLateThunk(void* owner, void* prepared,
        std::array<vk::DescriptorSet, Shader::Backend::MaxDescriptorSets>& sets,
        std::array<u8, Shader::Backend::MaxDescriptorSets>& counts,
        boost::container::static_vector<u32, 128>& offsets) {
    static_cast<NativeRenderer*>(owner)->BindLate(*static_cast<PreparedDraw*>(prepared), sets,
                                                  counts, offsets);
}

void NativeRenderer::BindLate(PreparedDraw& p,
        std::array<vk::DescriptorSet, Shader::Backend::MaxDescriptorSets>& sets,
        std::array<u8, Shader::Backend::MaxDescriptorSets>& counts,
        boost::container::static_vector<u32, 128>& offsets) {
    HandlePath handle_path{"BindLate (sequencer-side bind)"}; // FEAT-SGT-079 (free13)
    // As PushBindings does for a long-lived set, without the stream: the key without the
    // offsets, the table, and on a miss a set written at once (it is bound right after, and
    // another thread may find it in the table as soon as the lock is given up).
    const Pipeline& pipeline = *p.pipeline;
    DrawBindings& b = p.bindings;
    const vk::Device vk_device = r.instance.GetDevice();
    static thread_local std::vector<u64> key;
    static thread_local std::vector<vk::WriteDescriptorSet> updates;
    static thread_local std::vector<vk::DescriptorBufferInfo> infos;
    static thread_local std::vector<u64> handles;
    const auto fits = [](const vk::DescriptorBufferInfo& info) {
        return info.buffer && info.range != VK_WHOLE_SIZE && info.offset <= 0xFFFFFFFFull;
    };
    for (u32 index = 0; index < b.grouped_writes.size() && index < sets.size(); ++index) {
        const auto& writes = b.grouped_writes[index];
        if (writes.empty() || index == pipeline.PushSet()) continue;
        const u32 dynamic = pipeline.DynamicBuffers(index);
        auto& prepared_key = b.descriptor_keys[index];
        if (dynamic == 0 || offsets.size() + dynamic > offsets.capacity()) continue; // CanBindLate
        prepared_key.RefreshBuffers<false>();
        const auto& words = prepared_key.words;
        const size_t at = offsets.size();
        offsets.resize(at + dynamic, 0u);
        key.assign(words.begin(), words.end());
        for (const auto& entry : prepared_key.buffers) {
            const u64 buffer = words[entry.word];
            const u64 offset = words[entry.word + 1];
            const u64 range = words[entry.word + 2];
            if (entry.slot >= dynamic || buffer == 0 || range == VK_WHOLE_SIZE ||
                offset > 0xFFFFFFFFull) {
                continue;
            }
            offsets[at + entry.slot] = static_cast<u32>(offset);
            key[entry.word + 1] = 0;
        }
        const XXH128_hash_t wide = XXH3_128bits(key.data(), key.size() * sizeof(u64));
        counts[index] = static_cast<u8>(dynamic);
        const vk::DescriptorSetLayout layout = pipeline.SetLayout(index);
        const u64 layout_key = u64(VkDescriptorSetLayout(layout));
        std::scoped_lock lock{long_sets_mutex};
        Native::LockTime::LeafHold leaf_hold_2515{Native::LockTime::LeafLongSets}; // FEAT-SGT-079 (free26)
        if (const auto kept = long_sets.entries.Find(wide.low64, wide.high64)) {
            CheckKeptSet(writes, "a kept long-lived set bound late (BindLate; no write recorded)"); // FEAT-SGT-079 (free14)
            sets[index] = kept;
            ++long_sets.late_hits;
            continue;
        }
        const vk::DescriptorSet set = MakeLongSet(layout);
        if (!set) continue; // as a draw the recorder finds no set for: not bound
        size_t buffer_count = 0;
        for (const auto& write : writes) {
            if (write.pBufferInfo) buffer_count += write.descriptorCount;
        }
        updates.clear();
        infos.clear();
        infos.reserve(buffer_count);
        handles.clear();
        handles.push_back(layout_key);
        for (const auto& write : writes) {
            auto update = write;
            update.dstSet = set;
            if (write.pBufferInfo) {
                const size_t first = infos.size();
                for (u32 n = 0; n < write.descriptorCount; ++n) {
                    auto info = write.pBufferInfo[n];
                    handles.push_back(u64(VkBuffer(info.buffer)));
                    if (write.descriptorType == vk::DescriptorType::eStorageBuffer &&
                        write.dstBinding + n < dynamic && fits(info)) {
                        info.offset = 0;
                    }
                    infos.push_back(info);
                }
                if (write.descriptorType == vk::DescriptorType::eStorageBuffer) {
                    update.descriptorType = vk::DescriptorType::eStorageBufferDynamic;
                }
                update.pBufferInfo = infos.data() + first;
            } else if (write.pImageInfo) {
                for (u32 n = 0; n < write.descriptorCount; ++n) {
                    handles.push_back(u64(VkImageView(write.pImageInfo[n].imageView)));
                    handles.push_back(u64(VkSampler(write.pImageInfo[n].sampler)));
                }
            }
            updates.push_back(update);
        }
        vk_device.updateDescriptorSets(
            vk::ArrayProxy<const vk::WriteDescriptorSet>{static_cast<u32>(updates.size()),
                                                         updates.data()}, {});
        // A handle of the set that died after the draw went into its packet: the recorder
        // has dropped that handle's sets already and would not see this one. It is used for
        // this draw and written again once the GPU ran the draw's list.
        bool died = long_sets.dead_count - p.late_dead_seq > long_sets.dead_ring.size();
        for (u64 n = p.late_dead_seq; !died && n < long_sets.dead_count; ++n) {
            const u64 dead = long_sets.dead_ring[n % long_sets.dead_ring.size()];
            died = std::ranges::find(handles, dead) != handles.end();
        }
        if (died || !StoreLongSet(wide.low64, wide.high64, layout, set, handles)) {
            long_sets.retired.push_back({p.late_retire_tick, layout_key, set});
            ++long_sets.late_not_kept;
        } else {
            ++long_sets.late_made;
        }
        sets[index] = set;
    }
}

vk::DescriptorSet NativeRenderer::MakeLongSet(vk::DescriptorSetLayout layout) {
    const vk::Device vk_device = r.instance.GetDevice();
    // PERF-GTS-376: a set of a dropped entry first (the GPU is done with it).
    const u64 layout_key = u64(VkDescriptorSetLayout(layout));
    if (!long_sets.retired.empty()) {
        const u64 done = r.scheduler.GetWorkSemaphore()->KnownGpuTick();
        while (!long_sets.retired.empty() && MarkFree(long_sets.retired.front().tick, done)) {
            const auto& ready = long_sets.retired.front();
            long_sets.spare[ready.layout].push_back(ready.set);
            long_sets.retired.pop_front();
        }
    }
    if (const auto it = long_sets.spare.find(layout_key);
        it != long_sets.spare.end() && !it->second.empty()) {
        const vk::DescriptorSet set = it->second.back();
        it->second.pop_back();
        ++long_sets.rewritten;
        return set;
    }
    for (u32 attempt = 0; attempt < 2; ++attempt) {
        if (long_sets.pools.empty() || attempt == 1) {
            long_sets.pools.push_back(TakeDescriptorPool());
        }
        const vk::DescriptorSetAllocateInfo alloc{
            .descriptorPool = long_sets.pools.back(),
            .descriptorSetCount = 1,
            .pSetLayouts = &layout,
        };
        vk::DescriptorSet set{};
        if (vk_device.allocateDescriptorSets(&alloc, &set) == vk::Result::eSuccess) {
            return set;
        }
    }
    return {};
}

bool NativeRenderer::AheadRetained(const PreparedDraw& p, size_t info_index,
                                   const vk::DescriptorBufferInfo& info) {
    // FIX-GTS-393: with SHADGT_AHEAD_UPLOAD_MB a prepared draw's constants are bound from the
    // ahead arena (PERF-GTS-377), not from one of the list's upload chunks. Parallel recording
    // only took a buffer info for upload memory when its buffer was one of those chunks, so
    // with the arena on it refused every draw (742,275 of 840,428 in 10 s at Tokyo, all at
    // this check). The arena's bytes hold as a chunk's do: the segments are marked with the
    // tick of the list being recorded, and no thread writes there before the GPU ran it. The
    // mark is made again here, for the list open now (a Splice since the commit opened a new
    // one), and the position is checked against the head as at the commit.
    const auto& arena = ahead_arena;
    if (!arena.buffer || info.buffer != arena.handle || info.range == 0 ||
        info.range == VK_WHOLE_SIZE) {
        return false;
    }
    for (const auto& upload : p.uploads) {
        if (upload.info != info_index || upload.size != info.range || upload.ahead == ~u64{0} ||
            (upload.ahead & (arena.capacity - 1)) != info.offset) {
            continue;
        }
        vk::DescriptorBufferInfo again;
        return AheadCommit(upload.ahead, upload.size, again) && again.offset == info.offset;
    }
    return false;
}

bool NativeRenderer::StoreLongSet(u64 hash, u64 check, vk::DescriptorSetLayout layout,
                                  vk::DescriptorSet set, std::span<const u64> handles) {
    // FIX-GTS-503: a sampler dropped between the draw's lookups and here (its note possibly taken
    // before this set existed) would leave the set kept for good, found again by a new sampler
    // given the same handle value. Used for this draw only, as a set whose handle died.
    if (HoldsDroppedSampler(handles)) {
        return false;
    }
    long_sets.entries.Insert(hash, check, u64(VkDescriptorSetLayout(layout)), set);
    Native::LockTime::NoteOrdered(Native::LockTime::OrdSharedSet); // FEAT-SGT-079 (ordered1)
    if (skip_empty_long_sets_upkeep && long_sets.entries.Size() == LongSetLimit + 1) {
        long_sets_over_limit.store(true, std::memory_order_release);
    }
    // PERF-GTS-378: a list per handle (a multimap walked a handle they all hold at each insert).
    // FIX-SGT-044: the set goes once into each distinct handle's list, and a list is thinned by
    // ids and serials (Native::KeptSetUsers), so a pass always removes more than half of it.
    // The ahead upload arena lives as long as the renderer and is left out.
    long_sets.users.Add(hash, check, handles, u64(VkBuffer(ahead_arena.handle)));
    ++long_sets.made;
    return true;
}

bool NativeRenderer::HoldsDroppedSampler(std::span<const u64> handles) {
    if (SamplersDropped() == 0) {
        return false; // none ever dropped (the usual case: the table far from its budget)
    }
    std::scoped_lock lock{sampler_mutex};
    for (const auto& [tick, sampler] : retired_samplers) {
        const u64 dropped = u64(VkSampler(sampler->Handle()));
        if (std::ranges::find(handles, dropped) != handles.end()) {
            return true;
        }
    }
    return false;
}

void NativeRenderer::DropLongSets(std::span<const u64> dead_handles) {
    for (const u64 handle : dead_handles) {
        long_sets.dead_ring[long_sets.dead_count++ % long_sets.dead_ring.size()] = handle; // PERF-GTS-398
        // The open list may have bound the set: it is written again only after the GPU ran it.
        const u64 tick = r.scheduler.CurrentTick() + 1;
        NoteMark(1, tick);
        const bool had_sets = long_sets.users.Drop(handle, [&](u64 hash, u64 check) {
            vk::DescriptorSet set{};
            u64 layout = 0;
            if (!long_sets.entries.Erase(hash, check, set, layout)) {
                return;
            }
            ++long_sets.dropped;
            // DIAG-SGT-019: by what was destroyed (the sets are empty with the switch off)
            ++stats.miss_diag_drops[stats.miss_diag_views.contains(handle) ? 0
                                    : stats.miss_diag_buffers_seen.contains(handle) ? 1 : 2];
            if (layout == handle) {
                ++long_sets.unused_sets; // its layout goes: no pipeline can use it again
            } else {
                long_sets.retired.push_back({ListMark(tick), layout, set}); // out of the table
            }
        });
        if (had_sets) long_sets.spare.erase(handle); // sets of a layout that goes
    }
}

void NativeRenderer::FlushLongSets() {
    // The open list may bind these sets: the pools are reset once the GPU ran it.
    const u64 tick = r.scheduler.CurrentTick() + 1;
    NoteMark(2, tick);
    {
        std::scoped_lock chunk_lock{chunk_mutex};
        for (const auto pool : long_sets.pools) {
            retiring_pools.emplace_back(tick, pool);
        }
    }
    long_sets.pools.clear();
    long_sets.entries.Clear();
    long_sets.users.Clear();
    long_sets.retired.clear();
    long_sets.spare.clear();
    long_sets.unused_sets = 0;
    ++long_sets.flushes;
}

static int RecorderBinderWanted() {
    // FEAT-SGT-022: PushBindings on a thread of its own, on by default (GT7 at Alsace: 55.0 to
    // 57.2 fps); SHADGT_RECORDER_BINDER=0 off, =2 a drain after every job. Not with parallel
    // recording (its captures and pending updates are the recorder's) nor with the descriptor
    // diagnostics, whose counters the recorder reports.
    static const int wanted = [] {
        const char* env = std::getenv("SHADGT_RECORDER_BINDER");
        const bool asked = env && *env;
        const int mode = !asked ? 1 : env[0] == '1' || env[0] == '2' ? env[0] - '0' : 0;
        if (mode == 0) return 0;
        const char* reuse_diag = std::getenv("SHADGT_DIAG_DESCRIPTOR_REUSE");
        if (ParallelRecordingRequested() || DescriptorAllocDiagEnabled() ||
            (reuse_diag && reuse_diag[0] == '1')) {
            if (asked) {
                LOG_WARNING(Render_Vulkan, "FEAT-SGT-022: SHADGT_RECORDER_BINDER is ignored with "
                                           "parallel recording or the descriptor diagnostics");
            }
            return 0;
        }
        return mode;
    }();
    return wanted;
}

NativeRenderer::DrawBindings& NativeRenderer::NextBindings() {
    RecordContext& c = Ctx();
    auto* const binder = CtxBinder(); // FEAT-SGT-079: this context's
    if (!binder) {
        return c.binding_slots[0];
    }
    const u32 slot = c.binding_next++ % RecordContext::BindingSlots;
    namespace OT = Native::OrderedTiming;
    const u64 from = OT::Enabled() ? OT::Ticks() : 0;
    binder->WaitDone(c.binding_jobs[slot]);
    if (OT::Enabled()) OT::NoteBinder(OT::BinderWaitTicks, OT::Ticks() - from);
    return c.binding_slots[slot];
}

NativeRenderer::BindInputs NativeRenderer::TakeBindInputs(Stream& s, const DrawBindings& b) {
    BindInputs inputs;
    inputs.generation = registry->Generation() + unmap_generation.load(std::memory_order_acquire) +
                        buffer_generation + UnmarkedReleases() + // FEAT-SGT-079 (free47)
                        SamplersDropped(); // FIX-GTS-503
    inputs.pipeline_epoch = s.pipelines.InvalidationEpoch();
    inputs.invalidate = std::exchange(s.binding_commands_stale, false);
    inputs.push = b.push;
    return inputs;
}

void NativeRenderer::RunBindJob(void* owner, BindJob& job, CommandRing&) {
    // PERF-SGT-335 (diagnostics builds only): the binder times the binds of the draws the
    // recorder times. Its own flag was never set and stayed on, so every bind read the thread's
    // CPU time and the clock at each of its nine phases while the recorder and the command
    // thread waited for it: GT7's menus ran at 31 frames a second, 56 with the sample followed.
    NATIVE_DIAGNOSTIC(t_timed = job.inputs.timed);
    static_cast<NativeRenderer*>(owner)->PushBindingsWith(*job.pipeline, job.bind_point,
                                                          *job.bindings, *job.stream, job.cmd,
                                                          job.inputs);
}

void NativeRenderer::PushBindings(const Pipeline& pipeline, vk::PipelineBindPoint bind_point,
                                  DrawBindings& b) {
    if (Common::BindlessOn()) {
        PushBindless(pipeline, bind_point, b); // FEAT-SGT-082: no sets, no binder
        return;
    }
    LongSetsUpkeep();
    Stream& s = Ctx().stream;
    RecordContext& c = Ctx();
    const u8 binder_index = ContextIndex();
    auto& binder = binders[binder_index]; // FEAT-SGT-079: this context's
    if (!binder && RecorderBinderWanted() != 0 && s.cmd.Ring()) {
        binder = std::make_unique<Native::RecorderBinder<BindJob>>(this, &RunBindJob);
        binder_mode = RecorderBinderWanted();
        LOG_WARNING(Render_Vulkan, "FEAT-SGT-022: descriptor binds are made on a binder thread{}",
                    binder_mode == 2 ? ", one at a time (SHADGT_RECORDER_BINDER=2)" : "");
    }
    namespace OT = Native::OrderedTiming;
    // FEAT-SGT-022: the binds of a draw whose bindings sit in a slot go to the binder; the
    // command thread replays them where this placeholder is. Others (prepared draws, parallel
    // captures) are made here, after the binder's.
    const bool in_slot = &b >= c.binding_slots.data() &&
                         &b < c.binding_slots.data() + c.binding_slots.size();
    // A prepared draw's bindings live in it, kept until its jobs have run (FreePrepared).
    PreparedDraw* const binding_prepared = Ctx().binding_prepared; // FEAT-SGT-079
    const bool in_prepared = binding_prepared && &b == &binding_prepared->bindings;
    if (binder && (in_slot || in_prepared) && !parallel_binding_capture && s.cmd.Ring()) {
        const u64 from = OT::Enabled() ? OT::Ticks() : 0;
        BindJob& job = binder->Next();
        if (OT::Enabled()) OT::NoteBinder(OT::BinderWaitTicks, OT::Ticks() - from);
        job.pipeline = &pipeline;
        job.bind_point = bind_point;
        job.bindings = &b;
        job.stream = &s;
        job.cmd = s.cmd.OnRing(&binder->Ring());
        job.inputs = TakeBindInputs(s, b);
        job.inputs.on_binder = true;
        NATIVE_DIAGNOSTIC(job.inputs.timed = t_timed); // PERF-SGT-335
        const u64 seq = binder->Push();
        if (in_slot) {
            c.binding_jobs[&b - c.binding_slots.data()] = seq;
        } else {
            binding_prepared->binder_job = seq;
            binding_prepared->binder_index = binder_index;
        }
        auto* const owner = binder.get();
        s.cmd.Control([owner, seq](Scheduler& scheduler) {
            owner->WaitDone(seq);
            // FEAT-SGT-079 (free23): a placeholder reached after a later job's of this binder finds its
            // commands replayed already (with that job's); replaying from there would move the ring's
            // replayed mark back and run spent commands again. Skipped and counted (must be 0).
            const u64 start = owner->Ring().Replayed(), end = owner->End(seq);
            if (end >= start) {
                scheduler.ReplayFrom(owner->Ring(), start, end);
                owner->Replayed(seq);
            } else {
                Native::LockTime::Count(Native::LockTime::g_free_phase.binder_late);
            }
        });
        OT::NoteBinder(OT::BinderJobs);
        if (binder_mode == 2) DrainBinder();
        return;
    }
    if (binder) {
        DrainBinder();
        OT::NoteBinder(OT::BinderInline);
    }
    PushBindingsWith(pipeline, bind_point, b, s, s.cmd, TakeBindInputs(s, b));
}

namespace {
/// FEAT-SGT-082: the recorder's last looked-up buffer device addresses, emptied when handles die.
struct BufferAddressCache {
    std::array<std::pair<u64, u64>, 128> entries{};
    u64 epoch = 0;
    u64 Get(vk::Device device, vk::Buffer buffer) {
        if (const u64 now = g_buffer_size_epoch.load(std::memory_order_acquire); now != epoch) {
            entries.fill({});
            epoch = now;
        }
        const u64 handle = u64(VkBuffer(buffer));
        auto& entry = entries[((handle >> 4) ^ (handle >> 11)) & 127];
        if (entry.first != handle) {
            entry = {handle, u64(device.getBufferAddress(vk::BufferDeviceAddressInfo{.buffer = buffer}))};
        }
        return entry.second;
    }
};
thread_local BufferAddressCache t_buffer_addresses;

/// FEAT-SGT-085: what an image binding binds (a view or a sampler, never both).
u64 ImageHandle(const vk::DescriptorImageInfo& info) {
    return u64(VkImageView(info.imageView)) | u64(VkSampler(info.sampler));
}
} // namespace

u64 NativeRenderer::SettleHeap(BindlessHeap& heap) {
    bool died = false;
    // As Slots: the open list may read a dropped slot, so it frees after that list ran.
    const u64 sequence = heap.Settle(r.scheduler.CurrentTick() + 1, died);
    if (died) g_buffer_size_epoch.fetch_add(1, std::memory_order_release); // buffers died too
    return sequence;
}

void NativeRenderer::GiveBackTableWindows(std::vector<u32> windows, u64 tick) {
    if (windows.empty()) return;
    BindlessHeap::Get(r.instance.GetDevice())->GiveBackWindows(windows, tick);
}

u32 NativeRenderer::HeapSlot(BindlessHeap& heap, u64 handle, u32 kind) {
    u32 slot = 0;
    if (handle == 0 || heap.Cached(handle, kind, slot)) return slot;
    slot = 0;
    const u64 start = Native::MemoCountsOn() ? __rdtsc() : 0; // FEAT-SGT-086
    const u8 wanted = u8(kind);
    if (heap.Slots({&handle, 1}, {&wanted, 1}, {&slot, 1}, r.scheduler.CurrentTick() + 1,
                   [this](u64 tick) { return r.scheduler.IsFree(tick); })) {
        g_buffer_size_epoch.fetch_add(1, std::memory_order_release); // buffers died too
    }
    if (start) Native::MemoCount(Native::MemoSlotTicks, __rdtsc() - start);
    Native::MemoCount(Native::MemoSlotLookup);
    return slot;
}

u64 NativeRenderer::BufferAddress(DrawBindings& b, vk::Buffer buffer) {
    // (a buffer that died since the bind began may have had this one's handle value)
    if (Native::DeadHandles::pending.load(std::memory_order_acquire)) SettleHeap(*b.heap);
    return t_buffer_addresses.Get(r.instance.GetDevice(), buffer);
}

void NativeRenderer::BeginTables(std::span<const Shader::Info* const> stages, DrawBindings& b) {
    // FEAT-SGT-094: (KeepPixel asked all this for a kept stage; a phase may turn since.)
    const bool kept = b.pixel.kept;
    // Retained draws keep their own tables, made from the writes.
    if (kept) {
    } else if (!Common::BindlessOn() || !Native::DirectTablesOn() || RetainedDrawsOn() || CtxBinder()) return;
#if !defined(NDEBUG)
    static const bool frozen = std::getenv("SHADGT_A82_FREEZE_CAPTURE") != nullptr;
    if (frozen) return; // it swaps a buffer after the bind
#endif
    BindlessHeap* const heap = BindlessHeap::Get(r.instance.GetDevice());
    if (!heap || !heap->Valid()) return; // PushBindless says so
    b.direct_tables = true;
    b.verify_tables = !kept && Native::g_direct_tables_verify.load(std::memory_order_relaxed);
    b.heap = heap;
    // (A kept stage's slots are of the sequence they were bound in: SettleTables looks again if it moved.)
    if (!kept) b.slot_sequence = SettleHeap(*heap);
    b.table_sets = 0;
    std::array<size_t, Shader::Backend::MaxDescriptorSets> rows{}, words{};
    for (const auto* stage : stages) {
        if (!stage) continue;
        const u32 set = Shader::Backend::StageSet(u32(stage->sw_stage));
        const size_t pictures = stage->images.size() + stage->samplers.size();
        if (stage->buffers.empty() && pictures == 0) continue;
        rows[set] += stage->buffers.size();
        words[set] += pictures;
        b.table_sets |= 1u << set;
    }
    for (u32 set = 0; set < rows.size(); ++set) {
        if (!(b.table_sets & (1u << set))) continue;
        if (set == 0 && kept) continue; // FEAT-SGT-094
        // Rows 0 and 1 (PushBindless), a row a buffer, then a slot word a picture and a sampler.
        b.tables[set].reserve(8 + rows[set] * 4 + words[set]);
        b.tables[set].assign(8 + rows[set] * 4, 0u);
        b.table_next[set] = 8;
    }
}

void NativeRenderer::TableBuffer(DrawBindings& b, u32 set, const std::array<u32, 4>& row,
                                 const vk::DescriptorBufferInfo& info) {
    const u32 entry = b.table_next[set];
    b.table_next[set] += 4;
    u32* const out = b.tables[set].data() + entry;
    u32 place = 0;
    if (row[3] == 1) {
        std::copy(row.begin(), row.end(), out);
    } else if (row[3] != 0 && info.buffer) {
        const u64 adjust = row[0];
        const u64 handle = u64(VkBuffer(info.buffer));
        u64 range = info.range;
        if (range == VK_WHOLE_SIZE) {
            const u64 whole = Native::BufferSizes::Find(handle);
            range = whole > info.offset ? whole - info.offset : 0;
        }
        const u64 start = info.offset + adjust;
        out[2] = u32(range > adjust ? std::min<u64>(range - adjust, 0xFFFFFFFFull) : 0);
        out[3] = row[3];
        static std::atomic<u32> logged{};
        if (row[3] == 2) {
            // (a buffer that died since the bind began may have had this one's handle value)
            if (Native::DeadHandles::pending.load(std::memory_order_acquire)) SettleHeap(*b.heap);
            const u64 base_address = t_buffer_addresses.Get(r.instance.GetDevice(), info.buffer);
            if (base_address == 0) {
                if (logged.fetch_add(1) < 4) {
                    LOG_ERROR(Render_Vulkan, "FEAT-SGT-085: a bound buffer has no device address");
                }
                b.failed = true;
            }
            out[0] = u32(base_address + start);
            out[1] = u32((base_address + start) >> 32);
        } else {
            if (start > 0xFFFFFFFFull) {
                if (logged.fetch_add(1) < 4) {
                    LOG_ERROR(Render_Vulkan, "FEAT-SGT-085: a bound buffer starts past 4 GB");
                }
                b.failed = true;
            }
            out[0] = HeapSlot(*b.heap, handle, BindlessHeap::Buffer);
            out[1] = u32(start);
            place = entry | set << 16 | u32(BindlessHeap::Buffer) << 24;
        }
    }
    b.buffer_places.push_back(place);
}

void NativeRenderer::TablePictures(DrawBindings& b, u32 set, u32 kind, u32 first, const u32* slots) {
    auto& table = b.tables[set];
    for (u32 i = first; i < b.images.size(); ++i) {
        const u64 handle = ImageHandle(b.images[i]);
        b.image_places.push_back({handle, u32(table.size()) | set << 16 | kind << 24});
        table.push_back(slots ? slots[i - first] : HeapSlot(*b.heap, handle, kind));
    }
}

bool NativeRenderer::SettleTables(DrawBindings& b) {
    const bool dropped = !b.heap->SlotsHold(b.slot_sequence);
    bool hold = !dropped;
    for (size_t i = 0; hold && i < b.images.size(); ++i) {
        hold = ImageHandle(b.images[i]) == b.image_places[i].handle;
    }
    if (hold) return false;
    b.pixel.run = 0; // FEAT-SGT-094: a picture swapped is this draw's own
    Native::MemoCount(dropped ? Native::MemoTablesAgain : Native::MemoTablesSwapped);
    b.slot_sequence = SettleHeap(*b.heap);
    const auto put = [&](u32 place, u64 handle) {
        b.tables[(place >> 16) & 0xff][place & 0xffff] = HeapSlot(*b.heap, handle, place >> 24);
    };
    for (size_t i = 0; i < b.images.size(); ++i) {
        auto& at = b.image_places[i];
        at.handle = ImageHandle(b.images[i]);
        put(at.place, at.place >> 24 == BindlessHeap::Sampler ? u64(VkSampler(b.images[i].sampler))
                                                             : u64(VkImageView(b.images[i].imageView)));
    }
    for (size_t i = 0; i < b.buffers.size(); ++i) {
        if (b.buffer_places[i]) put(b.buffer_places[i], u64(VkBuffer(b.buffers[i].buffer)));
    }
    return true;
}

void NativeRenderer::VerifyTables(const DrawBindings& b, std::span<const std::vector<u32>> built, u32 used) {
    Native::MemoCount(Native::MemoVerified);
    bool same = used == b.table_sets;
    u32 set = 0;
    size_t word = 0;
    for (u32 i = 0; same && i < built.size(); ++i) {
        if (!(used & (1u << i))) continue;
        set = i;
        const auto& direct = b.tables[i];
        const size_t n = std::min(direct.size(), built[i].size());
        word = size_t(std::mismatch(direct.begin(), direct.begin() + n, built[i].begin()).first -
                      direct.begin());
        same = word == n && direct.size() == built[i].size();
    }
    if (same) return;
    Native::MemoCount(Native::MemoVerifyDiffered);
    static std::atomic<u32> logged{};
    if (logged.fetch_add(1) < 16) {
        const auto at = [&](std::span<const u32> table) { return word < table.size() ? table[word] : 0u; };
        LOG_WARNING(Render_Vulkan, "FEAT-SGT-085: tables differ: sets {:#x} / {:#x}, set {} sizes {} / {}, "
                    "word {}: {:#x} written by the bind, {:#x} from the writes ({} buffers, {} pictures)",
                    b.table_sets, used, set, b.tables[set].size(), built[set].size(), word,
                    at(b.tables[set]), at(built[set]), b.buffers.size(), b.images.size());
    }
}

// FEAT-SGT-087: GT7's cockpit view binds 46,700 pictures and 25,700 samplers a frame for 3,900 draws,
// 1.15 us a draw spread over the walk of the stage's resource list, a memo look-up a T#, a sampler
// look-up an S# and the pictures' own state. A stage whose T#s and S#s came before is bound from a record
// of what they resolved to.
//
// In a paused scene 28% of the stages still never had a set that came before, by one T# in 20: a picture
// (the light grid as a rule) that the game puts at a new address every frame. Such places are found
// (LearnMoves) and left out of the record and its key; the picture there is looked up by itself, in the
// memo BindTextures keeps of it, and put in its place (FindMoves).
//
// A record holds what a memo hit relies on, for all of the stage's pictures at once: no picture made,
// dropped or reused over theirs since and nothing unmapped (PicturesHold), the slots still their
// views' and samplers' (BindlessHeap::Owns), the samplers those SamplerFor would answer with
// (SamplerState). What a picture may have pending is read from the picture itself at every bind, as a
// memo hit reads it, and settled the same way. All else goes through BindTextures.
NativeRenderer::PicturePlan& NativeRenderer::PicturePlanOf(PictureSets& sets, const Shader::Info& stage) {
    const u64 mixed = (stage.identity ^ (u64(reinterpret_cast<uintptr_t>(&stage)) << 16)) *
                      0x9E3779B97F4A7C15ull;
    PicturePlan* const ways = &sets.plans[(mixed >> (64 - PictureSets::PlanBits)) * PictureSets::Ways];
    for (u32 i = 0; i < PictureSets::Ways; ++i) {
        if (ways[i].stage == &stage && ways[i].identity == stage.identity) return ways[i];
    }
    Native::MemoCount(Native::MemoSetPlans);
    if (ways[0].identity == stage.identity || ways[1].identity == stage.identity) {
        Native::MemoCount(Native::MemoSetPlansMoved);
    }
    ways[1] = ways[0];
    PicturePlan& plan = ways[0];
    plan = {};
    plan.stage = &stage;
    plan.identity = stage.identity;
    const size_t parts = stage.images.size() + stage.samplers.size();
    // (0xaa3822a3: BindTextures remembers none of its pictures.)
    if (parts == 0 || parts > plan.at.size() || stage.pgm_hash == 0xaa3822a3 || CompositionReads(stage)) {
        return plan;
    }
    static thread_local std::vector<u64> layout;
    layout.clear();
    const auto add = [&]<typename Sharp>(const Shader::SharpFetch<Sharp>& fetch, bool plain, u16 how,
                                         u64 flags) {
        using Fetch = Shader::SharpFetch<Sharp>;
        u16 at = PicturePlan::Computed;
        if (plain && fetch.summary == Fetch::Summary::SingleLoad &&
            fetch.offsets[0] < PicturePlan::Computed) {
            at = fetch.offsets[0];
            plan.words = std::max<u32>(plan.words, u32(at) + u32(Fetch::N));
        } else if (plain && fetch.summary == Fetch::Summary::Invalid) {
            at = PicturePlan::Literal;
        } else if (plain && fetch.summary == Fetch::Summary::MultiLoad && fetch.load_mask == 0) {
            at = PicturePlan::Literal;
            layout.insert(layout.end(), fetch.immediates.begin(), fetch.immediates.end());
        }
        plan.at[plan.images + plan.samplers] = at | how;
        layout.push_back(flags | u64(fetch.summary) << 56 | u64(at == PicturePlan::Computed) << 61 |
                         u64(at == PicturePlan::Literal) << 62);
    };
    for (const auto& image : stage.images) {
        if (image.is_written || image.mip_fallback_mode == Shader::MipStorageFallbackMode::DynamicIndex) {
            return plan;
        }
        const bool any_type = image.post_op == Shader::SharpFetchPostOp::ConvertCubeTo2DArray;
        add(image.sharp_fetch, !image.is_r128,
            u16((image.is_depth ? PicturePlan::Depth : 0) | (any_type ? PicturePlan::AnyType : 0)),
            u64(image.is_depth) | u64(image.is_array) << 1 | u64(image.is_r128) << 2 |
                u64(image.constant_mip_index) << 8 | u64(image.mip_fallback_mode) << 16 |
                u64(image.post_op) << 32);
        ++plan.images;
    }
    for (const auto& sampler : stage.samplers) {
        // (DisableAnisoIfSingleLod reads a word of a T# too.)
        const bool unjudged = sampler.post_op == Shader::SharpFetchPostOp::ClearAnisoRatioAndThreshold;
        add(sampler.sharp_fetch, sampler.post_op != Shader::SharpFetchPostOp::DisableAnisoIfSingleLod,
            unjudged ? PicturePlan::Unjudged : u16{0},
            u64(sampler.is_depth) | u64(sampler.explicit_lod) << 1 | u64(sampler.is_cube) << 2 |
                u64(sampler.post_op) << 32 | u64{1} << 63);
        ++plan.samplers;
    }
    plan.layout = XXH3_64bits(layout.data(), layout.size() * sizeof(u64));
    plan.usable = true;
    if (const auto it = sets.watches.find(plan.identity); it != sets.watches.end()) {
        plan.moving = it->second->moving;
    }
    return plan;
}

// A slot the shader does not read holds whatever its memory held (FIX-GT7-043), so a T# that binds empty
// and an S# that is none each become one value, and the bits of a T# that nothing here reads are left
// out. (In GT7's paused cockpit view this alone matched no more stages than the raw words.)
namespace {
struct TextureWords {
    std::array<u64, 4> used{};
    std::array<std::array<u16, 64>, 2> empty{}; ///< [depth][data format], a bit a number format
    TextureWords() {
        AmdGpu::Image all{};
        all.base_address = ~u64{0};
        all.min_lod = ~u64{0};
        all.data_format = ~u64{0};
        all.num_format = ~u64{0};
        all.width = ~u64{0};
        all.height = ~u64{0};
        all.dst_sel_x = ~u64{0};
        all.dst_sel_y = ~u64{0};
        all.dst_sel_z = ~u64{0};
        all.dst_sel_w = ~u64{0};
        all.base_level = ~u64{0};
        all.last_level = ~u64{0};
        all.tiling_index = ~u64{0};
        all.pow2pad = ~u64{0};
        all.type = ~u64{0};
        all.depth = ~u64{0};
        all.pitch = ~u64{0};
        all.base_array = ~u64{0};
        all.last_array = ~u64{0};
        all.alt_tile_mode = ~u64{0};
        std::memcpy(used.data(), &all, sizeof(used));
        for (u32 format = 0; format < 64; ++format) {
            for (u32 number = 0; number < 16; ++number) {
                AmdGpu::Image probe{};
                probe.base_address = 1;
                probe.type = u64(AmdGpu::ImageType::Color2D);
                probe.data_format = format;
                probe.num_format = number;
                const bool none = EmptyTexture(probe);
                // (ImageResource::GetSharp: a comparison reads these two only)
                const auto read = probe.GetDataFmt();
                const bool depth = read == AmdGpu::DataFormat::Format16 ||
                                   read == AmdGpu::DataFormat::Format32;
                empty[0][format] |= u16(none) << number;
                empty[1][format] |= u16(none || !depth) << number;
            }
        }
    }
};
} // namespace

u32 NativeRenderer::PictureWords(PictureSets& sets, const PicturePlan& plan,
                                 const Shader::Info& stage) const {
    if (stage.flattened_ud_buf.size() < plan.words) return 0;
    static const TextureWords rules;
    constexpr u64 Address = (u64{1} << 38) - 1;
    static_assert(sizeof(AmdGpu::Image) == 32 && sizeof(AmdGpu::Sampler) == 16);
    const u32* const flat = stage.flattened_ud_buf.data();
    u64* out = sets.words.data();
    for (u32 i = 0; i < plan.images; ++i) {
        const u16 how = plan.at[i], at = how & PicturePlan::Place;
        if (at == PicturePlan::Literal || ((plan.moving >> i) & 1)) continue;
        std::array<u64, 4> t;
        if (at == PicturePlan::Computed) {
            const AmdGpu::Image sharp = stage.images[i].GetSharp(stage);
            std::memcpy(t.data(), &sharp, sizeof(t));
        } else {
            std::memcpy(t.data(), flat + at, sizeof(t));
        }
        const bool typed = (t[1] >> 63) != 0 || (how & PicturePlan::AnyType);
        const u16 formats = rules.empty[how & PicturePlan::Depth ? 1 : 0][(t[0] >> 52) & 63];
        const bool bound = typed && (t[0] & Address) && !((formats >> ((t[0] >> 58) & 15)) & 1);
        for (u32 n = 0; n < 4; ++n) out[n] = bound ? t[n] & rules.used[n] : 0;
        out += 4;
    }
    for (u32 i = 0; i < plan.samplers; ++i) {
        const u16 how = plan.at[plan.images + i], at = how & PicturePlan::Place;
        if (at == PicturePlan::Literal) continue;
        AmdGpu::Sampler sampler;
        if (at == PicturePlan::Computed) {
            sampler = ReadBindingSampler(stage.samplers[i], stage, copy_literal_samplers);
        } else {
            std::memcpy(&sampler, flat + at, sizeof(sampler));
        }
        if (!(how & PicturePlan::Unjudged) && !sampler.Valid()) {
            out[0] = 7u << 9; // (one of those: no such anisotropy)
            out[1] = 0;
        } else {
            std::memcpy(out, &sampler, sizeof(sampler));
        }
        out += 2;
    }
    return u32(out - sets.words.data()) + 1; // (0: not read; a stage may have only literals)
}

void NativeRenderer::NoteMissedSet(const PictureSets& sets, const PicturePlan& plan,
                                   const Shader::Info& stage, u32 count, bool missed) {
    const u64 turn = frame % 16;
    if (turn > 3) return;
    static thread_local tsl::robin_map<const Shader::Info*, std::vector<std::vector<u64>>> seen;
    static thread_local u64 seen_from = 0;
    if (seen_from != frame - turn) {
        seen.clear();
        seen_from = frame - turn;
    }
    const std::span<const u64> now{sets.words.data(), count};
    if (turn < 3) {
        seen[&stage].emplace_back(now.begin(), now.end());
        return;
    }
    if (!missed) return;
    Native::MemoCount(Native::MemoMissSets);
    // Each T# and S# read, by its place in the words.
    struct Part {
        u32 at, words, index;
        bool sampler;
    };
    boost::container::static_vector<Part, PicturePlan::MaxParts> parts;
    u32 at = 0;
    for (u32 i = 0; i < u32(plan.images) + plan.samplers; ++i) {
        const bool sampler = i >= plan.images;
        if ((plan.at[i] & PicturePlan::Place) == PicturePlan::Literal) continue;
        if (!sampler && ((plan.moving >> i) & 1)) continue;
        parts.push_back({at, sampler ? 2u : 4u, sampler ? i - plan.images : i, sampler});
        at += sampler ? 2 : 4;
    }
    const auto differs = [&](const std::vector<u64>& old, const Part& part) {
        return !std::equal(now.begin() + part.at, now.begin() + part.at + part.words, old.begin() + part.at);
    };
    const std::vector<u64>* best = nullptr;
    size_t fewest = ~size_t{0};
    for (const auto& old : seen[&stage]) {
        if (old.size() != now.size()) continue;
        const size_t n = std::ranges::count_if(parts, [&](const Part& part) { return differs(old, part); });
        if (n < fewest) {
            fewest = n;
            best = &old;
        }
    }
    if (!best) {
        Native::MemoCount(Native::MemoMissStage);
        return;
    }
    Native::MemoCount(Native::MemoMissParts, fewest);
    static std::atomic<u32> logged{};
    static thread_local tsl::robin_map<u64, u32> of_program; // (a few lines of each, not all of one)
    const bool tell = logged.load(std::memory_order_relaxed) < 60 && of_program[stage.pgm_hash]++ < 2;
    for (const Part& part : parts) {
        if (!differs(*best, part)) continue;
        const u64* const a = best->data() + part.at;
        const u64* const c = now.data() + part.at;
        if (part.sampler) {
            Native::MemoCount(Native::MemoMissSampler);
        } else {
            constexpr u64 Address = (u64{1} << 38) - 1;
            if ((a[0] ^ c[0]) & Address) Native::MemoCount(Native::MemoMissAddress);
            if ((a[0] ^ c[0]) & ~Address) Native::MemoCount(Native::MemoMissWord0);
            if (a[1] != c[1]) Native::MemoCount(Native::MemoMissWord1);
            if (a[2] != c[2]) Native::MemoCount(Native::MemoMissWord2);
            if (a[3] != c[3]) Native::MemoCount(Native::MemoMissWord3);
        }
        if (tell && logged.fetch_add(1) < 60) {
            LOG_WARNING(Render_Vulkan, "FEAT-SGT-087: missed set: program {:#x}, {} of {} parts differ; {} {} "
                        "was {:016x} {:016x} {:016x} {:016x} is {:016x} {:016x} {:016x} {:016x}",
                        stage.pgm_hash, fewest, parts.size(), part.sampler ? "sampler" : "picture",
                        part.index, a[0], a[1], part.sampler ? 0 : a[2], part.sampler ? 0 : a[3], c[0], c[1],
                        part.sampler ? 0 : c[2], part.sampler ? 0 : c[3]);
        }
    }
}

u64 NativeRenderer::SamplerState() const {
    const float bias = RytyUpscale::TemporalMipBias().load(std::memory_order_relaxed);
    u32 bias_bits = 0;
    std::memcpy(&bias_bits, &bias, sizeof(bias_bits));
    return (sampler_cache_epoch.load(std::memory_order_acquire) & 0xffff) |
           (sampler_epoch.load(std::memory_order_acquire) & 0xffff) << 16 | u64(bias_bits) << 32;
}

bool NativeRenderer::PicturesHold(PictureSet& set) {
    if (set.unmap_generation != unmap_generation.load(std::memory_order_acquire)) return false;
    const u64 now = registry->NotedGeneration();
    if (now == set.generation) return true;
    Native::MemoCount(Native::MemoSetAsked, set.entries);
    const u16* const ids = set.Ids();
    for (u32 i = 0; i < set.entries; ++i) {
        if (Native::PictureIds::touched[ids[i]].load(std::memory_order_acquire) > set.generation) {
            return false;
        }
    }
    set.generation = now;
    return true;
}

bool NativeRenderer::PictureSetHolds(PictureSet& set, const AmdGpu::Regs& regs, const DrawBindings& b) {
    if (set.sampler_state != SamplerState() ||
        (set.Border() != PictureSet::NoBorder && set.Border() != regs.ta_bc_base.Address())) {
        Native::MemoCount(Native::MemoSetSamplers);
        return false;
    }
    if (!PicturesHold(set)) {
        Native::MemoCount(Native::MemoSetTouched);
        return false;
    }
    if (const u32 now = u32(b.slot_sequence); set.slot_sequence != now) {
        const u64* const handles = set.Handles();
        const u32* const slots = set.Slots();
        for (u32 i = 0; i < set.Count(); ++i) {
            const u32 kind = i < set.images ? BindlessHeap::Sampled : BindlessHeap::Sampler;
            if (handles[i] && !b.heap->Owns(kind, slots[i], handles[i])) {
                Native::MemoCount(Native::MemoSetSlots);
                return false;
            }
        }
        set.slot_sequence = now;
    }
    return true;
}

void NativeRenderer::NotePictureSetUse(PictureSet& set) const {
    if (set.frame == u32(frame)) return;
    set.frame = u32(frame);
    Native::MemoCount(Native::MemoSetUsed);
    Native::MemoCount(Native::MemoSetBytes, sizeof(set) + PictureSet::Bytes(set.Count(), set.entries));
}

bool NativeRenderer::FindMoves(PictureSets& sets, const PicturePlan& plan, const Shader::Info& stage,
                               const DrawBindings& b, bool keep) {
    const u64 generation = registry->Generation();
    const u64 unmapped = unmap_generation.load(std::memory_order_acquire);
    sets.moves_generation = generation;
    for (u64 left = plan.moving; left; left &= left - 1) {
        Native::MemoCount(Native::MemoSetMoves);
        PictureMove move{.at = u32(std::countr_zero(left))};
        const auto& image = stage.images[move.at];
        const auto tsharp = image.GetSharp(stage);
        if (EmptyTexture(tsharp)) { // as BindTextures' bind_null
            if (image.is_depth && image.post_op != Shader::SharpFetchPostOp::NativeCubeSampling) {
                move.view = u64(VkImageView(DepthStandIn(image.is_array, true)));
            }
            move.slot = HeapSlot(*b.heap, move.view, BindlessHeap::Sampled);
        } else {
            std::array<u64, 4> raw{};
            std::memcpy(raw.data(), &tsharp, sizeof(raw));
            const u32 flags = TextureMemoFlags(image, 1); // (one that reads several mips has no plan)
            TextureMemo& memo = Ctx().texture_memos[TextureMemoSlot(raw, flags)];
            if (!memo.entry || memo.flags != flags || memo.sharp != raw) {
                Native::MemoCount(Native::MemoSetMoveOther);
                return false;
            }
            if (memo.unmap_generation != unmapped ||
                (memo.registry_generation != generation &&
                 registry->UntouchedRange(memo.registry_generation, memo.range_begin, memo.range_end) != 1)) {
                Native::MemoCount(Native::MemoSetMoveChanged);
                return false;
            }
            move.entry = memo.entry;
            move.view = u64(VkImageView(memo.views[0]));
            const u32 now = u32(b.slot_sequence);
            move.slot = memo.slots[0];
            if (memo.slot_sequence != now &&
                (memo.slot_sequence == ~0u || !b.heap->Owns(BindlessHeap::Sampled, move.slot, move.view))) {
                move.slot = HeapSlot(*b.heap, move.view, BindlessHeap::Sampled);
            }
            if (keep) {
                memo.registry_generation = generation;
                memo.slots[0] = move.slot;
                memo.slot_sequence = move.slot ? now : ~0u;
            }
        }
        if (move.view && !move.slot) { // (a full heap)
            Native::MemoCount(Native::MemoSetMoveSlot);
            return false;
        }
        sets.move_list[sets.move_count++] = move;
    }
    return true;
}

bool NativeRenderer::UsePictureSet(PictureSet& set, const PictureSets& sets, const Shader::Info& stage,
                                   const AmdGpu::Regs& regs, DrawBindings& b) {
    const std::span<const PictureMove> moves = sets.Moves();
    Native::ImageEntry* const* const entries = set.Entries();
    // (Fetched ahead only: whether they are still there is asked first.)
    for (u32 i = 0; i < set.entries; ++i) {
        _mm_prefetch(reinterpret_cast<const char*>(entries[i]), _MM_HINT_T0);
    }
    if (!PictureSetHolds(set, regs, b)) return false;
    // The pictures are marked used at the record's first use in a frame (the bind that made it, or was
    // compared with it, marked them itself).
    const bool first = set.frame != u32(frame);
    const auto bring = [&](Native::ImageEntry& entry, bool mark) {
        if (mark) {
            Native::StampUse(entry, frame, OneOffTrackOn() && !entry.from_cpu ? 3 : 1); // as SeqBind
        }
        NoteSourcesRead(entry); // FEAT-SGT-079 (free33): before the flag is read below
        if (QuietPicture(entry) && !SourcesTakenLater(entry)) [[likely]] return true;
        HitApply(); // FEAT-SGT-079 (HITS): not a hit's work
        SettlePicture(entry);
        Native::MemoCount(Native::MemoSetSettled);
        // That may have made or dropped pictures: the rest of the record is asked again.
        if (PicturesHold(set) && (moves.empty() || registry->Generation() == sets.moves_generation)) {
            return true;
        }
        Native::MemoCount(Native::MemoSetTouched);
        return false;
    };
    // (Its use may be marked by the dispatch that wrote it in this frame, but not that it was sampled.)
    const bool track = OneOffTrackOn();
    for (const PictureMove& move : moves) {
        if (move.entry &&
            !bring(*move.entry, track || move.entry->last_use.load(std::memory_order_relaxed) != frame)) {
            return false;
        }
    }
    for (u32 i = 0; i < set.entries; ++i) {
        if (!bring(*entries[i], first)) return false;
    }
    const u32 table_set = Shader::Backend::StageSet(u32(stage.sw_stage));
    auto& table = b.tables[table_set];
    const size_t first_word = table.size(), first_image = b.images.size(), first_place = b.image_places.size();
    const u32 place = u32(first_word) | table_set << 16;
    const u64* const handles = set.Handles();
    for (u32 i = 0; i < set.images; ++i) {
        b.images.push_back({VK_NULL_HANDLE, vk::ImageView{Handle<VkImageView_T>(handles[i])},
                            vk::ImageLayout::eGeneral});
        b.image_places.push_back({handles[i], (place + i) | u32(BindlessHeap::Sampled) << 24});
    }
    for (u32 i = set.images; i < set.Count(); ++i) {
        b.images.push_back({vk::Sampler{Handle<VkSampler_T>(handles[i])}, VK_NULL_HANDLE,
                            vk::ImageLayout::eGeneral});
        b.image_places.push_back({handles[i], (place + i) | u32(BindlessHeap::Sampler) << 24});
    }
    table.insert(table.end(), set.Slots(), set.Slots() + set.Count());
    u32 done = 0;
    for (const PictureMove& move : moves) {
        b.images[first_image + move.at].imageView = vk::ImageView{Handle<VkImageView_T>(move.view)};
        b.image_places[first_place + move.at].handle = move.view;
        table[first_word + move.at] = move.slot;
        const u32 before = set.Slots()[move.at];
        b.sampled.insert(b.sampled.end(), entries + done, entries + before);
        if (move.entry) b.sampled.push_back(move.entry);
        done = before;
    }
    b.sampled.insert(b.sampled.end(), entries + done, entries + set.entries);
    NotePictureSetUse(set);
    return true;
}

bool NativeRenderer::LearnMoves(PictureSets& sets, PicturePlan& plan, const PictureNote& note,
                                const DrawBindings& b, const PictureStart& from) {
    auto& owned = sets.watches[plan.identity];
    if (!owned) owned = std::make_unique<PictureWatch>();
    PictureWatch& watch = *owned;
    if (plan.moving != watch.moving) { // (learnt by another copy of the plan)
        plan.moving = watch.moving;
        return true;
    }
    if (b.sampled.size() - from.sampled != size_t(std::popcount(note.bound))) return false;
    const u64 age = frame - watch.frame;
    if (watch.bound != 0 && age < PictureWatch::Frames) return false;
    const u64 generation = registry->NotedGeneration();
    u64 turned = 0, other = 0;
    if (watch.bound != 0 && age <= 3 * PictureWatch::Frames) {
        for (u64 left = watch.bound & note.bound; left; left &= left - 1) {
            const u32 i = u32(std::countr_zero(left));
            // (One touched since may be freed: not read. As for a record, one that was not is there.)
            const bool gone =
                Native::PictureIds::touched[watch.ids[i]].load(std::memory_order_acquire) > watch.generation ||
                watch.entries[i]->last_use.load(std::memory_order_relaxed) + PictureWatch::Frames - 2 < frame;
            if (gone != (((plan.moving >> i) & 1) != 0)) other |= u64{1} << i;
        }
        turned = other & watch.doubted;
    }
    watch.doubted = other & ~turned;
    watch.frame = frame;
    watch.generation = generation;
    watch.bound = 0;
    size_t at = from.sampled;
    for (u64 left = note.bound; left; left &= left - 1) {
        const u32 i = u32(std::countr_zero(left));
        const Native::ImageEntry* const entry = b.sampled[at++];
        if (entry->id.value == 0) continue;
        watch.entries[i] = entry;
        watch.ids[i] = entry->id.value;
        watch.bound |= u64{1} << i;
    }
    if (turned == 0) return false;
    Native::MemoCount(Native::MemoSetMoveTurned, std::popcount(turned));
    watch.moving ^= turned;
    plan.moving = watch.moving;
    return true;
}

void NativeRenderer::RecordPictureSet(PictureSets& sets, PictureSet* set, const PictureKey& key,
                                      const PicturePlan& plan, const PictureNote& note,
                                      const Shader::Info& stage, const AmdGpu::Regs& regs,
                                      const DrawBindings& b, const PictureStart& from) {
    const auto& table = b.tables[Shader::Backend::StageSet(u32(stage.sw_stage))];
    const u32 images = u32(stage.images.size()), samplers = u32(stage.samplers.size());
    const u32 count = images + samplers;
    const u32 bound = u32(b.sampled.size() - from.sampled);
    const u32 entries = u32(std::popcount(note.bound & ~plan.moving));
    if (note.unfit != Native::MemoCounters) {
        Native::MemoCount(note.unfit);
        return;
    }
    bool fit = !b.failed && b.images.size() == from.image + count && table.size() == from.word + count &&
               bound == u32(std::popcount(note.bound));
    for (u32 i = 0; fit && i < count; ++i) { // (a full heap gave none)
        fit = table[from.word + i] != 0 || ImageHandle(b.images[from.image + i]) == 0;
    }
    for (u32 i = 0; fit && i < bound; ++i) fit = b.sampled[from.sampled + i]->id.value != 0;
    if (!fit) {
        Native::MemoCount(Native::MemoSetUnfitSlot);
        return;
    }
    if (!set) {
        PictureSet* const ways = &sets.sets[(key.lo & ((1u << PictureSets::PlaceBits) - 1)) * PictureSets::Ways];
        set = !ways[0].data || (ways[1].data && u32(frame) - ways[0].frame >= u32(frame) - ways[1].frame)
                  ? &ways[0] : &ways[1];
    }
    const u32 bytes = u32(PictureSet::Bytes(count, entries));
    if (set->capacity < bytes) {
        auto& data = sets.data[size_t(set - sets.sets.data())];
        const u32 capacity = (bytes + 63) & ~63u;
        data = std::make_unique_for_overwrite<std::byte[]>(capacity);
        set->data = data.get();
        set->capacity = capacity;
    }
    set->key = key;
    set->generation = std::min(note.generation, registry->KeptUpTo()); // FEAT-SGT-079
    set->unmap_generation = note.unmap_generation;
    set->sampler_state = note.sampler_state;
    set->slot_sequence = u32(b.slot_sequence);
    set->images = u8(images);
    set->samplers = u8(samplers);
    set->entries = u8(entries);
    const bool border = std::ranges::any_of(stage.samplers, [&](const auto& sampler) {
        return ReadBindingSampler(sampler, stage, copy_literal_samplers).border_color_type.Value() ==
               AmdGpu::BorderColor::Custom;
    });
    set->Border() = border ? regs.ta_bc_base.Address() : PictureSet::NoBorder;
    for (u32 i = 0; i < count; ++i) {
        set->Handles()[i] = ImageHandle(b.images[from.image + i]);
        set->Slots()[i] = table[from.word + i];
    }
    size_t next = from.sampled;
    u32 kept = 0;
    for (u32 i = 0; i < images; ++i) {
        const Native::ImageEntry* const entry = (note.bound >> i) & 1 ? b.sampled[next++] : nullptr;
        if ((plan.moving >> i) & 1) {
            set->Handles()[i] = 0;
            set->Slots()[i] = kept;
        } else if (entry) {
            set->Entries()[kept] = const_cast<Native::ImageEntry*>(entry);
            set->Ids()[kept++] = entry->id.value;
        }
    }
    set->frame = u32(frame) - 1; // (counted as used in this frame)
    NotePictureSetUse(*set);
    Native::MemoCount(Native::MemoSetMade);
}

void NativeRenderer::VerifyPictureSet(const PictureSet& set, const PictureSets& sets, bool quiet,
                                      const PictureNote& note, const Shader::Info& stage,
                                      const DrawBindings& b, const PictureStart& from) {
    Native::MemoCount(Native::MemoSetVerified);
    const auto& table = b.tables[Shader::Backend::StageSet(u32(stage.sw_stage))];
    const u32 count = set.Count();
    // What UsePictureSet would have bound: the record's, and in their places the pictures that move.
    boost::container::static_vector<const Native::ImageEntry*, PicturePlan::MaxParts> expected;
    u32 done = 0;
    for (const PictureMove& move : sets.Moves()) {
        for (; done < set.Slots()[move.at]; ++done) expected.push_back(set.Entries()[done]);
        if (move.entry) expected.push_back(move.entry);
    }
    for (; done < set.entries; ++done) expected.push_back(set.Entries()[done]);
    bool same = b.images.size() == from.image + count && table.size() == from.word + count &&
                b.sampled.size() == from.sampled + expected.size();
    u32 at = 0;
    const PictureMove* move = sets.Moves().data();
    const PictureMove* const last = move + sets.Moves().size();
    for (u32 i = 0; same && i < count; ++i) {
        at = i;
        const bool moves = move != last && move->at == i;
        same = ImageHandle(b.images[from.image + i]) == (moves ? move->view : set.Handles()[i]) &&
               table[from.word + i] == (moves ? move->slot : set.Slots()[i]);
        move += moves;
    }
    for (u32 i = 0; same && i < expected.size(); ++i) {
        at = count + i;
        same = b.sampled[from.sampled + i] == expected[i];
    }
    static std::atomic<u32> logged{};
    if (!same) {
        Native::MemoCount(Native::MemoSetDiffered);
        if (logged.fetch_add(1) < 16) {
            LOG_WARNING(Render_Vulkan, "FEAT-SGT-087: record differs from the bind: program {:#x}, {} pictures "
                        "and {} samplers ({} not empty), bound {} and {}, first at {}", stage.pgm_hash,
                        set.images, set.samplers, set.entries, b.images.size() - from.image,
                        b.sampled.size() - from.sampled, at);
        }
    }
    if (quiet && !note.quiet) {
        Native::MemoCount(Native::MemoSetNotQuiet);
        if (logged.fetch_add(1) < 16) {
            LOG_WARNING(Render_Vulkan, "FEAT-SGT-087: a picture of program {:#x} had work pending that the "
                        "record did not see", stage.pgm_hash);
        }
    }
}

bool NativeRenderer::BindPictureSet(const Shader::Info& stage, const AmdGpu::Regs& regs,
                                    Shader::Backend::Bindings& binding, DrawBindings& b) {
#if defined(NDEBUG)
    static const bool allowed = !Common::DiagnosticsBuilt && QuietTextureBinds() && ReuseOn() &&
                                !CheckerboardDiagOn();
#else
    static constexpr bool allowed = false; // debug builds watch every bind
#endif
    if (!allowed || !Native::PictureSetsOn() || !b.TablesOnly() || Ctx().active_slots ||
        one_off_observer || !read_clean_sources || Native::OrderedTiming::Enabled() ||
        Ctx().commit.queueing || // (PERF-SGT-062: work queued ahead may still set a picture's flags)
        r.FrameDumpCollecting() || SceneTrace::Id()) {
        BindTextures(stage, regs, binding, b);
        return false;
    }
    auto& owned = Ctx().picture_sets;
    if (!owned) owned = std::make_unique<PictureSets>();
    PictureSets& sets = *owned;
    if (stage.images.empty() && stage.samplers.empty()) return false;
    PicturePlan& plan = PicturePlanOf(sets, stage);
    const u32 read = plan.usable ? PictureWords(sets, plan, stage) : 0;
    if (read == 0) {
        Native::MemoCount(Native::MemoSetNotPlain);
        BindTextures(stage, regs, binding, b);
        return false;
    }
    const XXH128_hash_t hash = XXH3_128bits(sets.words.data(), size_t(read - 1) * sizeof(u64));
    const PictureKey key{hash.low64 ^ plan.layout, hash.high64 ^ (plan.moving * 0x9E3779B97F4A7C15ull)};
    PictureSet* set = &sets.sets[(key.lo & ((1u << PictureSets::PlaceBits) - 1)) * PictureSets::Ways];
    const auto is = [&](const PictureSet& s) {
        return s.key.lo == key.lo && s.key.hi == key.hi && s.data;
    };
    if (!is(*set) && !is(*++set)) set = nullptr;
    const bool verify = Native::g_picture_sets_verify.load(std::memory_order_relaxed);
    if (verify) NoteMissedSet(sets, plan, stage, read - 1, !set);
    sets.move_count = 0;
    bool found = true; // the pictures that move, each in its memo
    if (!set) {
        Native::MemoCount(Native::MemoSetNew);
    } else {
        const char* const data = reinterpret_cast<const char*>(set->data);
        for (size_t at = 0; at < PictureSet::Bytes(set->Count(), set->entries); at += 64) {
            _mm_prefetch(data + at, _MM_HINT_T0);
        }
        found = plan.moving == 0 || FindMoves(sets, plan, stage, b, !verify);
        if (found && !verify && UsePictureSet(*set, sets, stage, regs, b)) {
            binding.unified += set->Count();
            return true;
        }
    }
    // Bound in full, and remembered. In the verify phase a record that holds is compared with it.
    const bool held = set && verify && found && PictureSetHolds(*set, regs, b);
    bool quiet = held;
    const auto is_quiet = [&](Native::ImageEntry& entry) {
        return !entry.large_layers && QuietPicture(entry, false);
    };
    for (u32 i = 0; quiet && i < set->entries; ++i) quiet = is_quiet(*set->Entries()[i]);
    for (const PictureMove& move : sets.Moves()) quiet = quiet && (!move.entry || is_quiet(*move.entry));
    PictureNote note;
    note.generation = registry->NotedGeneration();
    note.unmap_generation = unmap_generation.load(std::memory_order_acquire);
    note.sampler_state = SamplerState();
    const PictureStart from{b.images.size(), b.sampled.size(),
                            b.tables[Shader::Backend::StageSet(u32(stage.sw_stage))].size()};
    BindTextures(stage, regs, binding, b, &note);
    if (held) {
        VerifyPictureSet(*set, sets, quiet, note, stage, b, from);
        NotePictureSetUse(*set);
    } else if (!LearnMoves(sets, plan, note, b, from) && found) {
        // (Not when only a picture that moves was missing: the bind put it in its memo, and the
        // record is as good as before.)
        RecordPictureSet(sets, set, key, plan, note, stage, regs, b, from);
    }
    return false;
}

bool NativeRenderer::BindPictures(const Shader::Info& stage, const AmdGpu::Regs& regs,
                                  Shader::Backend::Bindings& binding, DrawBindings& b) {
    const u64 start = Native::MemoCountsOn() ? __rdtsc() : 0;
    const bool from_record = BindPictureSet(stage, regs, binding, b);
    if (stage.images.empty() && stage.samplers.empty()) return true;
    if (!start) return from_record;
    const u64 ticks = __rdtsc() - start;
    Native::MemoCount(Native::MemoPicStages);
    Native::MemoCount(Native::MemoPicTicks, ticks);
    if (from_record) {
        Native::MemoCount(Native::MemoSetHit);
        Native::MemoCount(Native::MemoSetHitTicks, ticks);
    }
    return from_record;
}

void NativeRenderer::NoteChangedSlots(const DrawBindings& b, std::span<const Shader::Info* const> stages,
                                      u64 key) {
    constexpr u32 Back = Native::MemoChBack;
    struct Seen {
        u64 last = ~0ull;
        std::array<u64, Back> frames{};
        std::array<std::vector<u64>, Back> values; // by frame % Back, a value a part
        std::vector<u8> kinds;
    };
    static thread_local tsl::robin_map<u64, Seen> seen;
    static thread_local std::vector<u64> values;
    static thread_local std::vector<u8> kinds;
    static thread_local std::vector<u32> flat;
    values.clear();
    kinds.clear();
    const auto add = [&](Native::MemoChKind kind, u64 value) {
        kinds.push_back(u8(kind));
        values.push_back(value);
    };
    std::array<u32, Shader::Backend::MaxDescriptorSets> next{};
    for (const auto* stage : stages) {
        if (!stage) continue;
        const u32 set = Shader::Backend::StageSet(u32(stage->sw_stage));
        for (const auto& desc : stage->buffers) {
            const u32* const row = b.tables[set].data() + 8 + next[set]++ * 4;
            if (desc.buffer_type == Shader::BufferType::Flatbuf) {
                flat = stage->flattened_ud_buf;
                add(Native::ChFlat, XXH3_64bits(flat.data(), flat.size() * sizeof(u32)));
                const auto clear = [&](size_t word) {
                    if (word < flat.size()) flat[word] = 0;
                };
                for (const auto& other : stage->buffers) {
                    using Fetch = decltype(other.sharp_fetch);
                    if (other.IsSpecial() || other.sharp_fetch.summary == Fetch::Summary::Invalid) continue;
                    const bool single = other.sharp_fetch.summary == Fetch::Summary::SingleLoad;
                    for (u32 i = 0; i < Fetch::N; ++i) {
                        if (single) clear(size_t(other.sharp_fetch.offsets[0]) + i);
                        else if (other.sharp_fetch.load_mask & (1u << i)) clear(other.sharp_fetch.offsets[i]);
                    }
                }
                add(Native::ChFlatRest, XXH3_64bits(flat.data(), flat.size() * sizeof(u32)));
                const size_t registers = std::min(stage->user_data.size(), flat.size());
                add(Native::ChFlatRead, XXH3_64bits(flat.data() + registers,
                                                    (flat.size() - registers) * sizeof(u32)));
            } else if (!desc.IsSpecial()) {
                const auto sharp = desc.GetSharp(*stage);
                add(Native::ChSharp, u64(sharp.base_address) ^ (u64(sharp.GetSize()) << 40));
                add(Native::ChRow, XXH3_64bits(row, 4 * sizeof(u32)));
            }
        }
    }
    for (const auto& at : b.image_places) {
        add(at.place >> 24 == BindlessHeap::Sampler ? Native::ChSampler : Native::ChPicture, at.handle);
    }
    Seen& at = seen[key];
    if (at.last == frame) return; // the same tag twice in a frame
    if (at.last == ~0ull || at.kinds != kinds) {
        at.frames.fill(~0ull);
        at.kinds = kinds;
    }
    at.last = frame;
    // The draw as it was 1 to Back frames ago (null: not seen then).
    std::array<const u64*, Back> old{};
    std::array<bool, Back> draw{}, bound{};
    bool any = false;
    for (u32 n = 0; n < Back && n < frame; ++n) {
        const u64 then = frame - n - 1;
        if (at.frames[then % Back] != then) continue;
        old[n] = at.values[then % Back].data();
        draw[n] = bound[n] = any = true;
    }
    const auto count = [](Native::MemoChKind kind, u32 back) { // (back == Back: in none of them)
        Native::MemoCount(Native::MemoCounter(Native::MemoChFirst + kind * (Back + 1) + back));
    };
    if (any) {
        Native::MemoCount(Native::MemoChDraws);
        for (size_t i = 0; i < values.size(); ++i) {
            const auto kind = Native::MemoChKind(kinds[i]);
            const bool picture = kind == Native::ChPicture || kind == Native::ChSampler;
            u32 back = Back;
            for (u32 n = Back; n-- > 0;) {
                if (old[n] && old[n][i] == values[i]) {
                    back = n;
                } else {
                    draw[n] &= kind == Native::ChRow; // (a copy's place is new every time)
                    bound[n] &= !picture;
                }
            }
            count(kind, back);
        }
        count(Native::ChDraw, u32(std::find(draw.begin(), draw.end(), true) - draw.begin()));
        count(Native::ChDrawBound, u32(std::find(bound.begin(), bound.end(), true) - bound.begin()));
    } else {
        Native::MemoCount(Native::MemoChNew);
    }
    at.values[frame % Back] = values;
    at.frames[frame % Back] = frame;
}

void NativeRenderer::PushBindless(const Pipeline& pipeline, vk::PipelineBindPoint bind_point,
                                  DrawBindings& b) {
    namespace Backend = Shader::Backend;
    Stream& s = Ctx().stream;
    const vk::Device vk_device = r.instance.GetDevice();
    BindlessHeap* const heap = BindlessHeap::Get(vk_device);
    std::call_once(bindless_pages_once, [&] {
        // Reads outside a buffer see the first half (zeros); writes outside go to the second.
        bindless_pages = device->CreateBuffer({.size = 64_KB,
                                               .usage = Native::Rhi::BufferUsageStorage |
                                                        Native::Rhi::BufferUsageDeviceAddress,
                                               .memory = Native::Rhi::MemoryKind::Upload,
                                               .name = "bindless zero page and sink"});
        if (bindless_pages && bindless_pages->Mapped()) {
            std::memset(bindless_pages->Mapped(), 0, 64_KB);
        }
        if (ParallelRecordingRequested()) {
            LOG_ERROR(Render_Vulkan, "FEAT-SGT-082: bindless mode does not support "
                                     "SHADGT_PARALLEL_RECORDING=1 (pass workers bind sets)");
        }
    });
    if (!heap || !heap->Valid() || !bindless_pages ||
        (!b.TablesOnly() && b.bindless_rows.size() != b.buffers.size()) ||
        (b.direct_tables && (b.buffer_places.size() != b.buffers.size() ||
                             b.image_places.size() != b.images.size()))) {
        static std::atomic<u32> logged{};
        if (logged.fetch_add(1) < 4) {
            LOG_ERROR(Render_Vulkan, "FEAT-SGT-082: draw not bound (heap {}, {} rows for {} buffers)",
                      heap && heap->Valid(), b.bindless_rows.size(), b.buffers.size());
        }
        b.failed = true;
        return;
    }

    // The heap stays bound across the list's pipelines (one compatible layout per bind point);
    // bound again after the list, a host pass or a shader-object bind forgot it.
    const auto bind_and_push = [&] {
        const auto stage_flags =
            pipeline.IsCompute() ? vk::ShaderStageFlagBits::eCompute : AllGraphicsStageBits;
        const vk::DescriptorSet heap_set = heap->Set();
        const vk::PipelineLayout layout = pipeline.GetLayout();
        if (std::exchange(s.binding_commands_stale, false)) {
            s.binding_commands.Invalidate();
        }
        s.binding_commands.Prepare(layout, u32(bind_point), 0, s.pipelines.InvalidationEpoch());
        if (!s.binding_commands.SameSet(0, heap_set)) {
            s.cmd.bindDescriptorSets(bind_point, layout, 0, heap_set, {});
            s.binding_commands.NoteSet(0, heap_set);
        }
        s.cmd.pushConstants(layout, stage_flags, 0u, sizeof(b.push), &b.push);
    };
    // FEAT-SGT-085: the bind wrote the tables: only their first words are left (row 0, row 1).
    if (b.direct_tables) {
        const bool settled = SettleTables(b);
        // FEAT-SGT-094: the kept stage's table is where the last draw uploaded it.
        auto& pixel = b.pixel;
        u32 upload = b.table_sets;
        if (pixel.kept && !settled && pixel.list == s.serial && pixel.commands == s.list) {
            upload &= ~1u;
            b.push.SetBindlessTable(0, pixel.table);
        }
        auto* const pages = r.buffer_cache.GetDirectMemory();
        const u64 l1_table = pages ? pages->L1Address() : 0;
        const u64 zeros = bindless_pages->GpuAddress();
        for (u32 set = 0; set < Backend::MaxDescriptorSets; ++set) {
            if (!(upload & (1u << set))) continue;
            u32* const head = b.tables[set].data();
            head[0] = u32(l1_table);
            head[1] = u32(l1_table >> 32);
            head[2] = u32(zeros);
            head[3] = u32(zeros >> 32);
            head[4] = u32(zeros + 32_KB);
            head[5] = u32((zeros + 32_KB) >> 32);
        }
        if (!b.verify_tables) {
            if (UploadTables(b, b.tables, upload)) {
                if (pixel.run != 0 && (upload & 1u)) {
                    pixel.list = s.serial;
                    pixel.commands = s.list;
                    pixel.table = b.push.BindlessTable(0);
                }
                bind_and_push();
            }
            return;
        }
    }
    // FEAT-SGT-083: a retained draw whose kept tables hold binds them as they are: no table
    // built, no slot looked up, nothing uploaded. Else its flattened user data and tables are
    // built and kept anew (below).
    PreparedDraw* const kept =
        Ctx().binding_retained && &Ctx().binding_retained->bindings == &b ? Ctx().binding_retained : nullptr;
    const u64 l1_address = r.buffer_cache.GetDirectMemory() ? r.buffer_cache.GetDirectMemory()->L1Address() : 0;
    const auto inputs_of = [&] {
        // What the tables are made of: buffers, rows, pictures and samplers.
        std::array<u64, 3> parts{};
        parts[0] = XXH3_64bits_withSeed(b.buffers.data(), b.buffers.size() * sizeof(b.buffers[0]), l1_address);
        parts[1] = XXH3_64bits(b.bindless_rows.data(), b.bindless_rows.size() * sizeof(b.bindless_rows[0]));
        static thread_local std::vector<u64> image_words;
        image_words.clear();
        for (const auto& image : b.images) {
            image_words.push_back(u64(VkImageView(image.imageView)));
            image_words.push_back(u64(VkSampler(image.sampler)));
            image_words.push_back(u64(image.imageLayout));
        }
        parts[2] = XXH3_64bits(image_words.data(), image_words.size() * sizeof(u64));
        return parts;
    };
    // FEAT-SGT-083: this table work's time, retained hits apart from the others.
    struct PushTimer {
        u64* total;
        std::chrono::steady_clock::time_point start;
        ~PushTimer() {
            if (total) {
                *total += u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now() - start).count());
            }
        }
    } push_timer{RetainedDrawsOn() && !pipeline.IsCompute() && !Ctx().binding_retained_verify
                     ? &retained.push_ns[kept || Ctx().binding_retained_m3 ? 0 : 1] : nullptr,
                 std::chrono::steady_clock::now()};
    bool check_kept = false;
    if (kept && PushKeptTables(*kept, b, inputs_of())) {
        ++retained.counts[28];
        if (!Ctx().binding_retained_verify) {
            bind_and_push();
            return;
        }
        check_kept = true; // built again below and compared with what was kept
    }
    const bool keep_tables = kept && KeepFlats(*kept, pipeline, b);
    if (kept && !check_kept) ++retained.counts[keep_tables ? 29 : 30];
    const std::array<u64, 3> kept_inputs = keep_tables ? inputs_of() : std::array<u64, 3>{};

    const u64 zero_page = bindless_pages->GpuAddress();
    const u64 sink = zero_page + 32_KB;
    auto* const memory = r.buffer_cache.GetDirectMemory();
    const u64 l1 = memory ? memory->L1Address() : 0;

    // Each stage set's table: row 0 {L1, zero page}, row 1 {sink}, a row a buffer ({address,
    // size, 2}, a guest {address, size, 1} or a heap {slot, start, size, 3}), then a slot
    // word a picture binding and a sampler, in the order the stage's writes were made.
    static thread_local std::array<std::vector<u32>, Backend::MaxDescriptorSets> tables;
    static thread_local std::vector<u64> handles;
    static thread_local std::vector<u8> kinds;
    static thread_local std::vector<u32> slots;
    static thread_local std::vector<std::pair<u8, u32>> where;
    std::array<u32, Backend::MaxDescriptorSets> buffer_count{};
    std::array<u32, Backend::MaxDescriptorSets> buffer_next{};
    const auto is_buffer = [](vk::DescriptorType type) {
        return type == vk::DescriptorType::eStorageBuffer ||
               type == vk::DescriptorType::eUniformBuffer ||
               type == vk::DescriptorType::eStorageBufferDynamic ||
               type == vk::DescriptorType::eUniformBufferDynamic;
    };
    for (size_t i = 0; i < b.writes.size(); ++i) {
        if (is_buffer(b.writes[i].descriptorType)) {
            buffer_count[b.write_sets[i]] += b.writes[i].descriptorCount;
        }
    }
    u32 used = 0;
    handles.clear();
    kinds.clear();
    where.clear();
    for (size_t i = 0; i < b.writes.size(); ++i) {
        const auto& write = b.writes[i];
        const u8 set = b.write_sets[i];
        auto& table = tables[set];
        if (!(used & (1u << set))) {
            used |= 1u << set;
            table.assign(8 + buffer_count[set] * 4, 0u);
            table[0] = u32(l1);
            table[1] = u32(l1 >> 32);
            table[2] = u32(zero_page);
            table[3] = u32(zero_page >> 32);
            table[4] = u32(sink);
            table[5] = u32(sink >> 32);
        }
        if (is_buffer(write.descriptorType)) {
            for (u32 j = 0; j < write.descriptorCount; ++j) {
                const size_t k = size_t(write.pBufferInfo + j - b.buffers.data());
                const u32 entry = 8 + buffer_next[set]++ * 4;
                if (k >= b.buffers.size() || k >= b.bindless_rows.size()) {
                    continue;
                }
                const auto& row = b.bindless_rows[k];
                const auto& info = b.buffers[k];
                if (row[3] == 1) {
                    std::copy(row.begin(), row.end(), table.begin() + entry);
                } else if (row[3] == 2 && row[2] != 0 && !info.buffer) {
                    b.failed = true; // PERF-SGT-478: read unchecked, so never without memory
                    return;
                } else if (row[3] == 2 && info.buffer) {
                    const u64 adjust = row[0];
                    // (a buffer that died since the bind began may have had this one's handle value)
                    if (Native::DeadHandles::pending.load(std::memory_order_acquire)) SettleHeap(*heap);
                    const u64 base_address = t_buffer_addresses.Get(vk_device, info.buffer);
                    if (base_address == 0) {
                        static std::atomic<u32> logged{};
                        if (logged.fetch_add(1) < 4) {
                            LOG_ERROR(Render_Vulkan, "FEAT-SGT-082: a bound buffer has no device address");
                        }
                        b.failed = true;
                        return;
                    }
                    const u64 address = base_address + info.offset + adjust;
                    u64 range = info.range;
                    if (range == VK_WHOLE_SIZE) {
                        const u64 whole = Native::BufferSizes::Find(u64(VkBuffer(info.buffer)));
                        range = whole > info.offset ? whole - info.offset : 0;
                    }
                    const u64 size = range > adjust ? std::min<u64>(range - adjust, 0xFFFFFFFFull) : 0;
                    table[entry] = u32(address);
                    table[entry + 1] = u32(address >> 32);
                    table[entry + 2] = u32(size);
                    table[entry + 3] = 2;
                } else if (row[3] == 3 && info.buffer) {
                    // The heap's slot for the whole buffer; the draw's start and size here.
                    const u64 adjust = row[0];
                    const u64 start = info.offset + adjust;
                    u64 range = info.range;
                    if (range == VK_WHOLE_SIZE) {
                        const u64 whole = Native::BufferSizes::Find(u64(VkBuffer(info.buffer)));
                        range = whole > info.offset ? whole - info.offset : 0;
                    }
                    if (start > 0xFFFFFFFFull) {
                        static std::atomic<u32> logged{};
                        if (logged.fetch_add(1) < 4) {
                            LOG_ERROR(Render_Vulkan, "FEAT-SGT-082: a bound buffer starts past 4 GB");
                        }
                        b.failed = true;
                        return;
                    }
                    const u64 size = range > adjust ? std::min<u64>(range - adjust, 0xFFFFFFFFull) : 0;
                    handles.push_back(u64(VkBuffer(info.buffer)));
                    kinds.push_back(u8(BindlessHeap::Buffer));
                    where.emplace_back(set, entry);
                    table[entry + 1] = u32(start);
                    table[entry + 2] = u32(size);
                    table[entry + 3] = 3;
                }
            }
            continue;
        }
        const bool sampler = write.descriptorType == vk::DescriptorType::eSampler;
        const bool storage = write.descriptorType == vk::DescriptorType::eStorageImage;
        if (!sampler && !storage && write.descriptorType != vk::DescriptorType::eSampledImage) {
            static std::atomic<u32> logged{};
            if (logged.fetch_add(1) < 4) {
                LOG_ERROR(Render_Vulkan, "FEAT-SGT-082: descriptor type {} has no bindless form",
                          vk::to_string(write.descriptorType));
            }
            continue;
        }
        for (u32 j = 0; j < write.descriptorCount; ++j) {
            const auto& image = write.pImageInfo[j];
            handles.push_back(sampler ? u64(VkSampler(image.sampler))
                                      : u64(VkImageView(image.imageView)));
            kinds.push_back(sampler ? u8(BindlessHeap::Sampler)
                                    : storage ? u8(BindlessHeap::Storage) : u8(BindlessHeap::Sampled));
            where.emplace_back(set, u32(table.size()));
            table.push_back(0);
        }
    }
    slots.resize(handles.size());
    // As DropLongSets: the open list may read a dropped slot, so it frees after that list ran.
    // Destroyed views and samplers leave the heap before the lookup (their handle values may
    // come back for new objects); a thread's own answers serve while none died.
    // (Both ways compared: from the heap's own map, so that a kept slot is not checked by itself.)
    if (heap->Slots(handles, kinds, slots, r.scheduler.CurrentTick() + 1,
                    [this](u64 tick) { return r.scheduler.IsFree(tick); }, b.verify_tables)) {
        g_buffer_size_epoch.fetch_add(1, std::memory_order_release); // buffers died too
    }
    for (size_t i = 0; i < where.size(); ++i) {
        tables[where[i].first][where[i].second] = slots[i];
    }
    if (b.direct_tables) VerifyTables(b, tables, used); // FEAT-SGT-085
    // FEAT-SGT-083: a retained draw's tables go to its kept memory (the same words as last
    // time: the block it has).
    if (keep_tables && StoreKeptTables(*kept, b, tables, used, kept_inputs, check_kept)) {
        bind_and_push();
        return;
    }
    if (UploadTables(b, tables, used)) bind_and_push();
}

bool NativeRenderer::UploadTables(DrawBindings& b, std::span<const std::vector<u32>> tables, u32 used) {
    namespace Backend = Shader::Backend;
    Stream& s = Ctx().stream;
    BindlessHeap* const heap = BindlessHeap::Get(r.instance.GetDevice());
    // The tables go to the open list's upload chunk and are read as uniform buffers: a window
    // slot covers 64 KB of the chunk from a 32 KB step, so a table up to 32 KB fits in the
    // window of its start. A thread keeps its window while the list and the chunk stay.
    struct OpenWindow {
        VkBuffer buffer = VK_NULL_HANDLE;
        u64 index = ~0ull;
        const Stream* stream = nullptr; // FEAT-SGT-079: the list's, not a tick's (two lists of a
        u64 serial = 0;                 // recorder may be recorded at one)
        u32 slot = 0;
    };
    static thread_local OpenWindow window;
    for (u32 set = 0; set < Backend::MaxDescriptorSets; ++set) {
        if (!(used & (1u << set))) continue;
        const u32 bytes = u32(tables[set].size() * sizeof(u32));
        if (bytes > BindlessHeap::WindowStride) {
            static std::atomic<u32> logged{};
            if (logged.fetch_add(1) < 4) {
                LOG_ERROR(Render_Vulkan, "FEAT-SGT-082: a stage table of {} bytes is over 32 KB",
                          bytes);
            }
            b.failed = true;
            return false;
        }
        const auto [buffer, offset, data] = Allocate(bytes, 16);
        if (!data) {
            b.failed = true;
            return false;
        }
        std::memcpy(data, tables[set].data(), bytes);
        const u64 index = offset / BindlessHeap::WindowStride;
        if (window.buffer != VkBuffer(buffer) || window.index != index || window.stream != &s ||
            window.serial != s.serial) {
            const u64 start = index * BindlessHeap::WindowStride;
            // Allocate took the table from the stream's newest chunk.
            const u64 whole = s.chunks.empty() ? 0 : s.chunks.back().buffer->Size();
            const u64 range = std::min<u64>(BindlessHeap::WindowBytes,
                                            whole > start ? whole - start : offset + bytes - start);
            const u32 slot = heap->TableWindow(buffer, start, range, r.scheduler.CurrentTick() + 1,
                                               [this](u64 tick) { return r.scheduler.IsFree(tick); });
            if (slot == 0) {
                static std::atomic<u32> logged{};
                if (logged.fetch_add(1) < 4) {
                    LOG_ERROR(Render_Vulkan, "FEAT-SGT-082: no table window slot left");
                }
                b.failed = true;
                return false;
            }
            s.table_windows.push_back(slot);
            window = {VkBuffer(buffer), index, &s, s.serial, slot};
        }
        const u64 in_window = offset - index * BindlessHeap::WindowStride;
        b.push.SetBindlessTable(set, u64(window.slot) | (in_window << 32));
    }
    return true;
}

// FEAT-SGT-083: the retained draws' kept memory.
namespace {
u32 BlockPage(u32 block) {
    return block >> 16;
}
u64 BlockOffset(u32 block) {
    return u64((block >> 4) & 0xfff) << 8;
}
} // namespace

u32 NativeRenderer::KeptAllocate(u32 bytes) {
    auto& a = kept_arena;
    u32 cls = 0;
    while (cls < RetainedArena::Classes && (256u << cls) < bytes) ++cls;
    if (cls == RetainedArena::Classes || bytes == 0) {
        ++a.refused;
        return ~0u;
    }
    while (!a.retiring.empty() && r.scheduler.IsFree(a.retiring.front().first)) {
        const u32 block = a.retiring.front().second;
        a.free[block & 15].push_back(block);
        a.retiring.pop_front();
    }
    if (!a.free[cls].empty()) {
        const u32 block = a.free[cls].back();
        a.free[cls].pop_back();
        ++a.blocks;
        return block;
    }
    const u64 size = u64{256} << cls;
    if (a.bump + size > RetainedArena::PageBytes) {
        BindlessHeap* const heap = BindlessHeap::Get(r.instance.GetDevice());
        if (a.pages.size() >= RetainedArena::MaxPages || !heap) {
            ++a.refused;
            return ~0u;
        }
        RetainedArena::Page page;
        page.buffer = device->CreateBuffer({.size = RetainedArena::PageBytes,
                                            .usage = Native::Rhi::BufferUsageStorage |
                                                     Native::Rhi::BufferUsageUniform |
                                                     Native::Rhi::BufferUsageDeviceAddress,
                                            .memory = Native::Rhi::MemoryKind::Upload,
                                            .name = "retained draw tables"});
        if (!page.buffer || !page.buffer->Mapped()) {
            ++a.refused;
            return ~0u;
        }
        page.handle = vk::Buffer{Handle<VkBuffer_T>(page.buffer->NativeHandle())};
        page.mapped = static_cast<u8*>(page.buffer->Mapped());
        for (u32 w = 0; w < page.windows.size(); ++w) {
            const u64 start = u64(w) * BindlessHeap::WindowStride;
            page.windows[w] = heap->KeptWindow(
                page.handle, start, std::min<u64>(BindlessHeap::WindowBytes, RetainedArena::PageBytes - start));
            if (page.windows[w] == 0) {
                ++a.refused; // (the window slots already taken stay unused)
                return ~0u;
            }
        }
        a.pages.push_back(std::move(page));
        a.bump = 0;
    }
    const u32 block = u32(a.pages.size() - 1) << 16 | u32(a.bump >> 8) << 4 | cls;
    a.bump += size;
    ++a.blocks;
    return block;
}

void NativeRenderer::KeptRetire(u32 block) {
    if (block == ~0u) return;
    // The list open now may read it: free once the GPU ran that list.
    kept_arena.retiring.emplace_back(r.scheduler.CurrentTick() + 1, block);
    --kept_arena.blocks;
}

bool NativeRenderer::KeepFlats(PreparedDraw& kept, const Pipeline& pipeline, DrawBindings& b) {
    if (kept.uploads.empty()) {
        return true;
    }
    if (kept.kept_flat_same && kept.kept_flats != ~0u) {
        return true; // the commit left them bound where they are kept
    }
    const auto stages = pipeline.GetStages();
    u32 total = 0;
    for (const auto& upload : kept.uploads) {
        total += u32(Common::AlignUp(u64(upload.size), 256));
    }
    // The kept tables point at the flats kept so far: built again from here on.
    kept.kept_drop = ~u64{0};
    const auto forget = [&] {
        // (b's buffers may still name the old block: given back only after this list.)
        KeptRetire(kept.kept_flats);
        kept.kept_flats = ~0u;
        kept.kept_flat.clear();
        kept.kept_flat_same = false;
    };
    const u32 block = KeptAllocate(total);
    if (block == ~0u) {
        forget();
        return false;
    }
    auto& page = kept_arena.pages[BlockPage(block)];
    u64 at = BlockOffset(block);
    kept.kept_flat.clear();
    for (const auto& upload : kept.uploads) {
        const Shader::Info* const stage =
            upload.flat_stage >= 0 && size_t(upload.flat_stage) < stages.size() ? stages[upload.flat_stage]
                                                                                : nullptr;
        if (!stage || stage->flattened_ud_buf.size() * sizeof(u32) != upload.size ||
            upload.info >= b.buffers.size()) {
            KeptRetire(block);
            forget();
            return false;
        }
        const auto* bytes = reinterpret_cast<const u8*>(stage->flattened_ud_buf.data());
        std::memcpy(page.mapped + at, bytes, upload.size);
        kept.kept_flat.insert(kept.kept_flat.end(), bytes, bytes + upload.size);
        b.buffers[upload.info] = vk::DescriptorBufferInfo{page.handle, at, upload.size};
        at += Common::AlignUp(u64(upload.size), 256);
    }
    KeptRetire(kept.kept_flats);
    kept.kept_flats = block;
    kept.kept_flat_same = true;
    return true;
}

bool NativeRenderer::PushKeptTables(PreparedDraw& kept, DrawBindings& b,
                                    const std::array<u64, 3>& inputs) {
    BindlessHeap* const heap = BindlessHeap::Get(r.instance.GetDevice());
    auto& miss = retained.kept_miss;
    if (kept.kept_tables == ~0u || !heap) {
        ++miss[0];
        return false;
    }
    if (!kept.uploads.empty() && !(kept.kept_flat_same && kept.kept_flats != ~0u)) {
        ++miss[kept.kept_flats != ~0u ? 1 : 2];
        return false;
    }
    for (u32 part = 0; part < inputs.size(); ++part) {
        if (kept.kept_inputs[part] != inputs[part]) {
            ++miss[3 + part];
            return false;
        }
    }
    if (!heap->SlotsHold(kept.kept_drop)) {
        ++miss[6];
        return false;
    }
    for (u32 set = 0; set < kept.kept_places.size(); ++set) {
        if (kept.kept_sets & (1u << set)) b.push.SetBindlessTable(set, kept.kept_places[set]);
    }
    return true;
}

bool NativeRenderer::StoreKeptTables(PreparedDraw& kept, DrawBindings& b,
                                     std::span<const std::vector<u32>> tables, u32 used,
                                     const std::array<u64, 3>& inputs, bool check) {
    BindlessHeap* const heap = BindlessHeap::Get(r.instance.GetDevice());
    const u64 drop = heap ? heap->DropSequence() : 1;
    if (!heap || (drop & 1)) {
        return false;
    }
    static thread_local std::vector<u32> words;
    words.clear();
    u32 bytes = 0;
    for (u32 set = 0; set < tables.size(); ++set) {
        if (!(used & (1u << set))) continue;
        words.insert(words.end(), tables[set].begin(), tables[set].end());
        bytes += u32(Common::AlignUp(tables[set].size() * sizeof(u32), 16));
    }
    if (check && (kept.kept_sets != used || words != kept.kept_words)) {
        ++retained.counts[31]; // the kept tables were not what they are made of now
        static std::atomic<u32> logged{};
        if (logged.fetch_add(1) < 16) {
            LOG_WARNING(Render_Vulkan, "FEAT-SGT-083: retained draw {:#x}: kept tables differ "
                        "from the tables built again ({} words, {} kept)",
                        kept.retained_tag, words.size(), kept.kept_words.size());
        }
    }
    if (kept.kept_tables == ~0u || kept.kept_sets != used || words != kept.kept_words) {
        const u32 block = KeptAllocate(bytes);
        if (block == ~0u) {
            return false;
        }
        auto& page = kept_arena.pages[BlockPage(block)];
        u64 at = BlockOffset(block);
        for (u32 set = 0; set < tables.size(); ++set) {
            if (!(used & (1u << set))) continue;
            const u32 table_bytes = u32(tables[set].size() * sizeof(u32));
            std::memcpy(page.mapped + at, tables[set].data(), table_bytes);
            const u64 index = at / BindlessHeap::WindowStride;
            kept.kept_places[set] = u64(page.windows[index]) | ((at - index * BindlessHeap::WindowStride) << 32);
            at += Common::AlignUp(u64(table_bytes), 16);
        }
        KeptRetire(kept.kept_tables);
        kept.kept_tables = block;
        kept.kept_sets = used;
        kept.kept_words = words;
    }
    kept.kept_drop = drop;
    kept.kept_inputs = inputs;
    for (u32 set = 0; set < kept.kept_places.size(); ++set) {
        if (used & (1u << set)) b.push.SetBindlessTable(set, kept.kept_places[set]);
    }
    return true;
}

namespace {
// FEAT-SGT-079 (ordered1, SHADGT_RECORDER_B_LOCKTIME=1; counting only): each set's resolved slots
// (buffer, offset, range / sampler, view, layout, from the set's descriptor key) against the same
// set of the previous push on this thread (a recorder, or the binder thread that pushes for it),
// graphics and compute apart.
struct RepeatPush {
    bool on = false, timed = false, all_same = true;
    u32 sets = 0;
    u64 ticks = 0;
    ~RepeatPush() {
        if (!on) return;
        namespace L = Native::LockTime;
        if (sets != 0) {
            L::NoteRepeat(L::RepPushAll, 1);
            if (all_same) L::NoteRepeat(L::RepPushSame, 1);
        }
        if (timed) {
            L::NoteRepeat(L::RepTimed, 1);
            L::NoteRepeat(L::RepTicks, ticks);
        }
    }
};
thread_local std::array<std::array<std::vector<u64>, Shader::Backend::MaxDescriptorSets>, 2> t_repeat_last;
template <typename Key, typename Writes>
void RepeatSet(RepeatPush& rp, bool compute, u32 index, const Key& key, const Writes& writes) {
    namespace L = Native::LockTime;
    const u64 from = rp.timed ? L::Ticks() : 0;
    if (index >= t_repeat_last[0].size()) return;
    auto& last = t_repeat_last[compute][index];
    ++rp.sets;
    if (!key.cacheable) {
        L::NoteRepeat(L::RepSetNoKey, 1);
        rp.all_same = false;
        last.clear();
    } else {
        const auto& w = key.words;
        // Word 0 is the set layout: a set of another layout compares as all different.
        const bool comparable = last.size() == w.size() && !w.empty() && last[0] == w[0];
        u64 buf_same = 0, buf_all = 0, img_same = 0, img_all = 0;
        size_t next = 1;
        for (const auto& write : writes) {
            next += 4;
            for (u32 n = 0; n < write.descriptorCount && next + 2 < w.size(); ++n, next += 3) {
                const bool same = comparable && w[next] == last[next] && w[next + 1] == last[next + 1] &&
                                  w[next + 2] == last[next + 2];
                if (write.pBufferInfo) {
                    ++buf_all;
                    buf_same += same;
                } else {
                    ++img_all;
                    img_same += same;
                }
            }
        }
        const bool set_same = comparable && std::equal(w.begin(), w.end(), last.begin());
        L::NoteRepeat(L::RepBufSame, buf_same);
        L::NoteRepeat(L::RepBufAll, buf_all);
        L::NoteRepeat(L::RepImgSame, img_same);
        L::NoteRepeat(L::RepImgAll, img_all);
        L::NoteRepeat(L::RepSetAll, 1);
        if (set_same) L::NoteRepeat(L::RepSetSame, 1);
        else rp.all_same = false;
        last.assign(w.begin(), w.end());
    }
    if (from != 0) rp.ticks += L::Ticks() - from;
}
} // namespace
void NativeRenderer::PushBindingsWith(const Pipeline& pipeline, vk::PipelineBindPoint bind_point,
                                      DrawBindings& b, Stream& s, const CmdBuf& cmdbuf,
                                      const BindInputs& inputs) {
    HandlePath handle_path{"PushBindingsWith (pushed or long-lived set)"}; // FEAT-SGT-079 (free13)
    // PERF-GTS-375 (SHADGT_LONG_LIVED_SETS=1, with SHADGT_DYNAMIC_BUFFER_OFFSETS=1): sets with
    // dynamic offsets are kept across lists. A list has about 40 draws, so its own cache reused
    // 18% of them; 93% match a set of the last 10 s (DIAG-GTS-373).
    static const bool long_sets_on = LongLivedSetsOn();
    // PERF-GTS-398: with parallel recording the table is the pass workers' too.
    static const bool long_sets_shared = ParallelRecordingRequested();
    // FEAT-SGT-022: and the binder's (locked as it is shared, without changing what is kept).
    const bool long_sets_locked = long_sets_shared || AnyBinder();
    auto* pending_owner = inputs.on_binder ? nullptr : FindParallelRuntime(this);
    if(!parallel_binding_capture && pending_owner)
        pending_owner->descriptor_updates.Flush(r.instance.GetDevice(),PendingDescriptorUpdates::Serial);
    Native::SlowCallTrace<9> trace{t_timed, "descriptor-bindings",
        {"push-constants", "groups-keys", "push-descriptor", "hash-lookup", "allocate",
         "copy-writes", "update-descriptors", "store-key", "bind-set"}};
    if (bind_point == vk::PipelineBindPoint::eGraphics && !inputs.on_binder) {
        trace.AccumulateInto(stats.bind_phase_ns, stats.bind_phase_calls); // DIAG-GTS-372
    }
    static const bool reuse_enabled = [] {
        const char* env = std::getenv("SHADGT_NATIVE_REUSE");
        return !(env && env[0] == '0');
    }();
    const bool reuse = reuse_enabled && !parallel_binding_capture;
    if (inputs.invalidate) {
        s.binding_commands.Invalidate(); // FIX-GTS-420, in the order the binds were asked for
    }
    if (reuse) {
        s.binding_commands.Prepare(pipeline.GetLayout(), u32(bind_point), inputs.generation,
                                   inputs.pipeline_epoch);
    }
    const auto stage_flags =
        pipeline.IsCompute() ? vk::ShaderStageFlagBits::eCompute : AllGraphicsStageBits;
    if (!parallel_binding_capture && (!reuse || !s.binding_commands.SamePush(inputs.push))) {
        cmdbuf.pushConstants(pipeline.GetLayout(), stage_flags, 0u, sizeof(inputs.push),
                             &inputs.push);
        if (reuse) s.binding_commands.NotePush(inputs.push);
    }
    if (b.writes.empty()) {
        return;
    }
    // SHD-002: each stage's writes go to its own set; one set may be pushed.
    trace.Next(1);
    if (!b.groups_ready) b.PrepareWriteGroups();
    const auto& by_set = b.grouped_writes;
    const bool built_here = b.key_layout != pipeline.GetLayout();
    if (built_here) b.PrepareDescriptorKeys(pipeline);
    const vk::Device vk_device = r.instance.GetDevice();
    static thread_local boost::container::small_vector<vk::WriteDescriptorSet, 64> updates;
    updates.clear();
    std::array<vk::DescriptorSet, Shader::Backend::MaxDescriptorSets> sets{};
    // PERF-GTS-374: a dynamic set's offsets (by binding), the infos its new set is written
    // with (offset 0) and its key without the offsets.
    static thread_local std::array<boost::container::static_vector<u32, 96>,
                                   Shader::Backend::MaxDescriptorSets> dynamic_offsets;
    static thread_local std::vector<vk::DescriptorBufferInfo> dynamic_infos;
    static thread_local std::vector<u64> dynamic_key;
    for (auto& offsets : dynamic_offsets) {
        if (!offsets.empty()) offsets.clear();
    }
    dynamic_infos.clear();
    dynamic_infos.reserve(512);
    const auto dynamic_offset_fits = [](const vk::DescriptorBufferInfo& info) {
        return info.buffer && info.range != VK_WHOLE_SIZE && info.offset <= 0xFFFFFFFFull;
    };
    PendingDescriptorUpdates* pending=parallel_binding_capture && pending_owner ? &pending_owner->descriptor_updates : nullptr;
    bool deferred=false;u64 staged_before=0;
    if(pending) {
        const auto check=[&] {
            const auto buffers=std::span<const vk::DescriptorBufferInfo>{b.buffers.data(),b.buffers.size()};
            const auto images=std::span<const vk::DescriptorImageInfo>{b.images.data(),b.images.size()};
            if(parallel_binding_capture->counts_proven)
                return pending->CheckCounts(parallel_binding_capture->ordinary_writes,parallel_binding_capture->ordinary_buffers,parallel_binding_capture->ordinary_images);
            return parallel_binding_capture->write_structure_proven
                ? pending->Check<true>(by_set,pipeline.PushSet(),buffers,images)
                : pending->Check(by_set,pipeline.PushSet(),buffers,images);
        };
        auto admission=check();
        if(admission==PendingDescriptorUpdates::Admission::Capacity) {
            NATIVE_DIAGNOSTIC(++pending->overflow_draws);
            pending->Flush(vk_device,PendingDescriptorUpdates::Capacity);
            admission=check(); // revalidate all rows; capacity may have stopped the first scan
        }
        deferred=admission==PendingDescriptorUpdates::Admission::Yes;
        if(!deferred) {
            const bool overflow=admission==PendingDescriptorUpdates::Admission::Capacity;
            if(!overflow)NATIVE_DIAGNOSTIC(++pending->unsupported_draws);
            pending->Flush(vk_device,overflow?PendingDescriptorUpdates::Capacity:PendingDescriptorUpdates::Unsupported);
        }
        staged_before=pending->staged_rows;
    }
    const bool alloc_diag = DescriptorAllocDiagEnabled();
    const unsigned alloc_kind = pipeline.IsCompute() ? 1 : 0;
    u32 alloc_misses = 0;
    if (alloc_diag && descriptor_alloc_owner != this) { descriptor_alloc_metrics = {}; std::fill_n(descriptor_bind_sets, 2, 0); std::fill_n(descriptor_bind_runs, 2, 0); std::fill_n(descriptor_bind_multi, 2, 0); descriptor_alloc_owner = this; }
    RepeatPush repeat_push; // FEAT-SGT-079 (ordered1)
    if (Native::LockTime::Timed()) { // FEAT-SGT-079 (views1): on the binder thread too (in no job there)
        repeat_push.on = true;
        repeat_push.timed = (++Native::LockTime::t_state.repeat_seq & 63) == 0;
    }
    try { for (u32 index = 0; index < by_set.size(); ++index) {
        auto& writes = by_set[index];
        if (writes.empty()) {
            continue;
        }
        if (index == pipeline.PushSet()) {
            continue; // recorded in the original set order after host updates
        }
        const vk::DescriptorSetLayout layout = pipeline.SetLayout(index);
        trace.Next(3, index, writes.size());
        // Cache values, never pointers into per-draw binding storage. Rebind even
        // on a hit so pipeline-layout switches and intervening passes remain safe.
        auto& prepared_key = b.descriptor_keys[index];
        // Preparation hashed the complete key. Commit changes only buffer slots;
        // recompute the same XXH3 hash only when those values actually changed.
        const bool key_changed = (!built_here || parallel_binding_capture || !SkipRedundantDescriptorWork()) &&
                                 prepared_key.RefreshBuffers<false>();
        const auto& key = prepared_key.words;
        const bool cacheable = prepared_key.cacheable;
        std::span<const u64> descriptor_key{key.data(), key.size()};
        if (repeat_push.on) RepeatSet(repeat_push, bind_point == vk::PipelineBindPoint::eCompute, index, prepared_key, writes); // FEAT-SGT-079 (ordered1)
        const u32 dynamic_buffers = pipeline.DynamicBuffers(index);
        u64 key_check = 0; // PERF-GTS-376: the other half of a dynamic set's 128-bit hash
        if (dynamic_buffers != 0) {
            // hashed below, without the offsets
        } else if (cacheable && (key_changed || (SkipRedundantDescriptorWork() && prepared_key.hash == 0))) {
            prepared_key.hash = Native::Parallel::AdaptiveXXH3(key.data(), key.size() * sizeof(u64));
            NATIVE_DIAGNOSTIC(++descriptor_hash_refreshed);
        } else if (cacheable) {
            NATIVE_DIAGNOSTIC(++descriptor_hash_reused);
        }
        u64 key_hash = cacheable ? prepared_key.hash : 0;
        // PERF-SGT-020 (SHADGT_DYNAMIC_RANGE_BUCKETS=0: as before): a kept set's key held each
        // buffer's exact range, and GT7's draws bind constant blocks of many sizes (about
        // 11,000 different ranges in a race). With 13,600 views and 144 buffers that made
        // 4 million different keys: 30% of a race's sets were new ones, made and written at
        // 19,000 a second, and the table was emptied every 20 s at its 200,000 limit
        // (DIAG-SGT-019). The range is rounded up to a power of two when the buffer still
        // holds it from this draw's offset, in the key and in the written set.
        static const bool range_buckets_on = [] {
            const char* env = std::getenv("SHADGT_DYNAMIC_RANGE_BUCKETS");
            return !(env && env[0] == '0');
        }();
        const bool bucket_ranges = range_buckets_on && long_sets_on && !long_sets_shared &&
                                   !pending && cacheable && dynamic_buffers != 0;
        if (dynamic_buffers != 0) {
            // PERF-GTS-374: the offsets go to the bind; the set is looked up without them.
            auto& offsets = dynamic_offsets[index];
            offsets.assign(dynamic_buffers, 0u);
            if (cacheable) dynamic_key.assign(key.begin(), key.end());
            size_t patch = 0;
            // PERF-GTS-391: a cacheable key lists every buffer info of the set in order, with
            // its binding, and RefreshBuffers has just made its words equal to the infos: the
            // offsets are taken from the key, without going over the writes and their infos
            // again (that loop was 1.6% of the recorder's CPU time in a race at Tokyo, at
            // 110,000 sets a second). The offsets and the key are the same as from the loop.
            if (cacheable) {
                for (const auto& entry : prepared_key.buffers) {
                    const u64 buffer = key[entry.word];
                    const u64 offset = key[entry.word + 1];
                    const u64 range = key[entry.word + 2];
                    if (entry.slot >= dynamic_buffers || buffer == 0 || range == VK_WHOLE_SIZE ||
                        offset > 0xFFFFFFFFull) {
                        continue;
                    }
                    offsets[entry.slot] = static_cast<u32>(offset);
                    dynamic_key[entry.word + 1] = 0;
                    if (bucket_ranges) {
                        dynamic_key[entry.word + 2] = BucketRange(
                            vk::Buffer{reinterpret_cast<VkBuffer>(buffer)},
                            offset, range);
                    }
                }
            } else
            for (const auto& write : writes) {
                if (!write.pBufferInfo) continue;
                for (u32 n = 0; n < write.descriptorCount; ++n, ++patch) {
                    const auto& info = write.pBufferInfo[n];
                    const u32 slot = write.dstBinding + n;
                    if (slot >= dynamic_buffers || !dynamic_offset_fits(info)) continue;
                    offsets[slot] = static_cast<u32>(info.offset);
                    if (cacheable && patch < prepared_key.buffers.size()) {
                        dynamic_key[prepared_key.buffers[patch].word + 1] = 0;
                    }
                }
            }
            if (cacheable) {
                descriptor_key = std::span<const u64>{dynamic_key.data(), dynamic_key.size()};
                const XXH128_hash_t wide =
                    XXH3_128bits(dynamic_key.data(), dynamic_key.size() * sizeof(u64));
                key_hash = wide.low64;
                key_check = wide.high64;
            }
        }
        // DIAG-GTS-373 (SHADGT_DIAG_DESCRIPTOR_REUSE=1): what dynamic buffer offsets would buy.
        // Counts only; nothing recorded changes.
        static const bool reuse_diag = [] {
            const char* env = std::getenv("SHADGT_DIAG_DESCRIPTOR_REUSE");
            return env && env[0] == '1';
        }();
        if (reuse_diag && cacheable && bind_point == vk::PipelineBindPoint::eGraphics) {
            static thread_local std::vector<u64> without_offsets;
            without_offsets.assign(key.begin(), key.end());
            for (const auto& patch : prepared_key.buffers) {
                without_offsets[patch.word + 1] = 0;
            }
            const u64 loose = Native::Parallel::AdaptiveXXH3(
                without_offsets.data(), without_offsets.size() * sizeof(u64));
            if (stats.reuse_diag_serial != s.serial) {
                stats.reuse_diag_serial = s.serial;
                stats.reuse_diag_in_list.clear();
            }
            if (stats.reuse_diag_frame_number != frame) {
                stats.reuse_diag_frame_number = frame;
                stats.reuse_diag_in_frame.clear();
            }
            ++stats.reuse_diag_sets;
            stats.reuse_diag_list += !stats.reuse_diag_in_list.insert(loose).second;
            stats.reuse_diag_frame += !stats.reuse_diag_in_frame.insert(loose).second;
            stats.reuse_diag_window += !stats.reuse_diag_in_window.insert(loose).second;
            stats.reuse_diag_exact += bool(s.descriptor_sets.Find(key_hash, descriptor_key));
        }
        // DIAG-SGT-019 (same switch): how each graphics set's lookup goes, and for a kept set
        // that is not found: whether the same key was made before, whether it names a view,
        // buffer or range never seen in a key, and which kinds of key words differ from the
        // nearest recent new key of the same layout. Counts only.
        if (reuse_diag && bind_point == vk::PipelineBindPoint::eGraphics && !long_sets_shared) {
            if (!cacheable) {
                ++stats.miss_diag_counts[0];
            } else if (dynamic_buffers == 0 || !long_sets_on) {
                ++stats.miss_diag_counts[1];
            } else if (long_sets.entries.Find(key_hash, key_check)) {
                ++stats.miss_diag_counts[2];
            } else {
                ++stats.miss_diag_counts[3];
                stats.miss_diag_remade += !stats.miss_diag_keys.insert(key_hash).second;
                static thread_local std::vector<u8> kinds;
                kinds.assign(descriptor_key.size(), u8{3});
                {
                    size_t next = 1;
                    for (const auto& write : writes) {
                        next += 4;
                        for (u32 n = 0; n < write.descriptorCount && next + 2 < kinds.size();
                             ++n, next += 3) {
                            const u8 first = write.pBufferInfo ? 0 : 4;
                            kinds[next] = first;
                            kinds[next + 1] = first + 1;
                            kinds[next + 2] = first + 2;
                        }
                    }
                }
                bool new_view = false, new_buffer = false, new_range = false;
                for (size_t w = 0; w < kinds.size(); ++w) {
                    const u64 value = descriptor_key[w];
                    if (kinds[w] == 5 && value) {
                        new_view |= stats.miss_diag_views.insert(value).second;
                    } else if (kinds[w] == 0 && value) {
                        new_buffer |= stats.miss_diag_buffers_seen.insert(value).second;
                    } else if (kinds[w] == 2) {
                        new_range |= stats.miss_diag_ranges.insert(value).second;
                    }
                }
                stats.miss_diag_new_view_sets += new_view;
                stats.miss_diag_new_buffer_sets += new_buffer;
                stats.miss_diag_new_range_sets += new_range;
                auto& recent = stats.miss_diag_recent[u64(VkDescriptorSetLayout(layout))];
                size_t best = ~size_t{0};
                const std::vector<u64>* nearest = nullptr;
                u32 best_kinds = 0;
                for (const auto& old : recent.keys) {
                    if (old.size() != descriptor_key.size()) continue;
                    size_t differ = 0;
                    u32 mask = 0;
                    for (size_t w = 0; w < old.size(); ++w) {
                        if (old[w] == descriptor_key[w]) continue;
                        ++differ;
                        mask |= 1u << kinds[w];
                    }
                    if (differ < best) {
                        best = differ;
                        best_kinds = mask;
                        nearest = &old;
                    }
                }
                if (!nearest) {
                    ++stats.miss_diag_first;
                } else {
                    ++stats.miss_diag_by_kinds[best_kinds];
                    stats.miss_diag_words += best;
                    {
                        std::scoped_lock names_lock{views_mutex};
                        Native::LockTime::LeafHold leaf_hold_3208{Native::LockTime::LeafViews}; // FEAT-SGT-079 (free26)
                        for (size_t w = 0; w < kinds.size(); ++w) {
                            if (kinds[w] != 5 || (*nearest)[w] == descriptor_key[w]) continue;
                            const auto name = stats.miss_diag_view_names.find(descriptor_key[w]);
                            ++stats.miss_diag_view_misses[name == stats.miss_diag_view_names.end()
                                                              ? std::string{"unnamed"}
                                                              : name->second];
                        }
                    }
                    if ((best_kinds & 4) && stats.miss_diag_sampled < 12 &&
                        (stats.miss_diag_counts[3] & 0x3ff) == 1) {
                        ++stats.miss_diag_sampled;
                        for (size_t w = 2; w < kinds.size(); ++w) {
                            if (kinds[w] != 2 || (*nearest)[w] == descriptor_key[w]) continue;
                            stats.miss_diag_samples += fmt::format(
                                " [{} words, word {}: range {:#x} was {:#x}, offset {:#x}, "
                                "buffer {:#x} was {:#x}]",
                                kinds.size(), w, descriptor_key[w], (*nearest)[w], key[w - 1],
                                descriptor_key[w - 2], (*nearest)[w - 2]);
                        }
                    }
                }
                if (recent.keys.size() < 64) {
                    recent.keys.emplace_back(descriptor_key.begin(), descriptor_key.end());
                } else {
                    recent.keys[recent.next++ % 64].assign(descriptor_key.begin(),
                                                           descriptor_key.end());
                }
            }
        }
        // PERF-GTS-396: for a draw captured for a parallel pass too. They were left out, so
        // every draw a worker recorded had its sets made and written anew by the recorder (25
        // descriptor rows a draw, 55,000 to 93,000 sets reused in 10 s at Tokyo where the
        // serial recorder reuses a million): 11.5 us a draw for 5.6. The worker binds a kept
        // set with its offsets as the recorder does (FIX-GTS-394); a new one's rows are
        // staged and written before the pass is handed over, and before any serial draw.
        bool long_lived = long_sets_on && dynamic_buffers != 0 && cacheable;
        // PERF-GTS-398: held from the lookup until the new set is in the table.
        std::unique_lock<std::mutex> long_lock{long_sets_mutex, std::defer_lock};
        Native::LockTime::LeafHold leaf_hold_long{Native::LockTime::LeafLongSets}; // FEAT-SGT-079 (free26)
        leaf_hold_long.Leave(); // entered where it locks
        if (long_lived) {
            if (long_sets_locked) long_lock.lock(), leaf_hold_long.Enter();
            else Native::LockTime::NoteFreeRead(Native::LockTime::FreeLongSetsUnlocked); // FEAT-SGT-079 (free1)
            if (const auto kept = long_sets.entries.Find(key_hash, key_check)) {
                CheckKeptSet(writes, "a kept long-lived set bound (found by its key; no write recorded)"); // FEAT-SGT-079 (free14)
                sets[index] = kept;
                ++long_sets.hits;
                NATIVE_DIAGNOSTIC(++stats.descriptor_reuses);
                continue;
            }
        }
        if (cacheable && !long_lived) {
            if (const auto reused = s.descriptor_sets.Find(key_hash, descriptor_key)) {
                CheckKeptSet(writes, "a list's cached set bound again (found by its key; no write recorded)"); // FEAT-SGT-079 (free14)
                sets[index] = reused;
                NATIVE_DIAGNOSTIC(++stats.descriptor_reuses);
                if (alloc_diag) ++descriptor_alloc_metrics.cache_hits[alloc_kind];
                continue;
            }
        }
        trace.Next(4);
        const u64 layout_key = u64(VkDescriptorSetLayout(layout));
        vk::DescriptorSet set{};
        if(parallel_binding_capture && parallel_binding_capture->ahead && !long_lived) {
            auto* ahead=parallel_binding_capture->ahead;
            if(ahead->pipeline_layout==pipeline.GetLayout() && ahead->layouts[index]==layout && ahead->sets[index]) {
                set=ahead->sets[index];++ahead->used_sets;ahead->context->used_sets.fetch_add(1,std::memory_order_relaxed);parallel_binding_capture->ahead_used=true;
            }
        }
        const bool ahead_hit=bool(set);
        if (long_lived) {
            set = MakeLongSet(layout);
            if (!set) long_lived = false; // as before, from the list's pools
        }
        if(!set)set=s.descriptor_reserve.Take(layout_key);
        const bool reserve_hit=bool(set) && !ahead_hit;
        if(reserve_hit)NATIVE_DIAGNOSTIC(++stats.descriptor_reserve_hits);
        if (alloc_diag) { if (reserve_hit) ++descriptor_alloc_metrics.reserve_hits[alloc_kind]; else if(!set) ++alloc_misses; }
        if(!set) {
        std::array<vk::DescriptorSetLayout, 32> layouts;
        layouts.fill(layout);
        std::array<vk::DescriptorSet, 32> allocated{};
        u32 allocate_count = u32(s.descriptor_reserve.BatchSize(layout_key));
        for (u32 attempt = 0; attempt < 3 && !set; ++attempt) {
            if (s.pools.empty() || attempt == 2) {
                if (alloc_diag) { if (s.pools.empty()) ++descriptor_alloc_metrics.pool_initial; else ++descriptor_alloc_metrics.pool_rotate; }
                s.pools.push_back(TakeDescriptorPool());
            }
            // A block may not fit: try one in the same pool, then one in a new pool.
            if (attempt != 0) allocate_count = 1;
            const vk::DescriptorSetAllocateInfo alloc{
                .descriptorPool = s.pools.back(),
                .descriptorSetCount = allocate_count,
                .pSetLayouts = layouts.data(),
            };
            NATIVE_DIAGNOSTIC(++stats.descriptor_allocate_calls);
#if !defined(NDEBUG)
            const bool sampled = alloc_diag && descriptor_alloc_metrics.NextSample();
            u64 cpu_before=0, cpu_after=0;
            const bool cpu_started = sampled && DescriptorThreadCpu100ns(cpu_before);
            const auto wall_start = sampled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
#endif
            const auto allocation_result = vk_device.allocateDescriptorSets(&alloc, allocated.data());
#if !defined(NDEBUG)
            if (alloc_diag) {
                u64 wall_ns=0; bool cpu_valid=false;
                if (sampled) {
                    wall_ns=std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-wall_start).count();
                    cpu_valid=cpu_started && DescriptorThreadCpu100ns(cpu_after) && cpu_after >= cpu_before;
                }
                const auto result = allocation_result == vk::Result::eSuccess ? Native::DescriptorResult::Success :
                    (allocation_result == vk::Result::eErrorOutOfPoolMemory || allocation_result == vk::Result::eErrorFragmentedPool)
                        ? Native::DescriptorResult::Capacity : Native::DescriptorResult::Other;
                descriptor_alloc_metrics.Attempt(allocate_count > 1, attempt, result, sampled, wall_ns, cpu_valid, cpu_valid ? cpu_after-cpu_before : 0);
            }
#endif
            if (allocation_result == vk::Result::eSuccess) {
                set = allocated[0];
                NATIVE_DIAGNOSTIC(stats.descriptor_allocations += allocate_count);
                if (allocate_count > 1) s.descriptor_reserve.Store(layout_key,
                    std::span<const vk::DescriptorSet>{allocated.data() + 1, allocate_count - 1});
            }
        }
        }
        if (!set) {
            static std::atomic<u32> logged{};
            if (Sample(logged)) {
                LOG_ERROR(Render_Vulkan, "NAT-100: no descriptor set for a draw");
            }
            continue;
        }
        // A miss needs mutable destinations. Hits and push sets borrow the original
        // writes directly; never leave a destination handle in per-draw storage.
        trace.Next(5);
        // PERF-GTS-398: a set a worker may find in the table is written before it is put
        // there, not staged or batched (a worker would bind it unwritten).
        const bool write_now = long_lived && long_sets_shared;
        if(deferred && !write_now) {
            pending->Stage(writes,set);
            // FIX-GTS-394: the staged rows too are written as dynamic buffers at offset 0 (as
            // the rows below are). They were staged as plain storage buffers at their offsets,
            // into a set whose layout has dynamic ones (SHADGT_DYNAMIC_BUFFER_OFFSETS=1).
            if(dynamic_buffers!=0)for(size_t u=pending->nw-writes.size();u<pending->nw;++u) {
                auto& row=pending->writes[u];
                if(!row.pBufferInfo || row.descriptorType!=vk::DescriptorType::eStorageBuffer)continue;
                row.descriptorType=vk::DescriptorType::eStorageBufferDynamic;
                auto* const infos=pending->buffers.data()+(row.pBufferInfo-pending->buffers.data()); // Stage's copies
                for(u32 n=0;n<row.descriptorCount;++n)
                    if(row.dstBinding+n<dynamic_buffers && dynamic_offset_fits(infos[n]))infos[n].offset=0;
            }
        }
        else Native::AppendDescriptorUpdates(writes,set,updates);
        if (dynamic_buffers != 0 && (!deferred || write_now)) {
            // PERF-GTS-374: written as dynamic buffers at offset 0 (the bind gives the offset).
            for (size_t u = updates.size() - writes.size(); u < updates.size(); ++u) {
                auto& update = updates[u];
                if (!update.pBufferInfo ||
                    update.descriptorType != vk::DescriptorType::eStorageBuffer) {
                    continue;
                }
                update.descriptorType = vk::DescriptorType::eStorageBufferDynamic;
                const size_t first = dynamic_infos.size();
                ASSERT_MSG(first + update.descriptorCount <= dynamic_infos.capacity(),
                           "PERF-GTS-374: more buffer writes than reserved");
                for (u32 n = 0; n < update.descriptorCount; ++n) {
                    auto info = update.pBufferInfo[n];
                    if (update.dstBinding + n < dynamic_buffers && dynamic_offset_fits(info)) {
                        if (bucket_ranges) { // PERF-SGT-020: as in the key
                            info.range = BucketRange(info.buffer, info.offset, info.range);
                        }
                        info.offset = 0;
                    }
                    dynamic_infos.push_back(info);
                }
                update.pBufferInfo = dynamic_infos.data() + first;
            }
        }
        if (write_now) {
            const size_t rows = writes.size();
            vk_device.updateDescriptorSets(
                vk::ArrayProxy<const vk::WriteDescriptorSet>{static_cast<u32>(rows),
                                                             updates.data() + (updates.size() - rows)}, {});
            updates.resize(updates.size() - rows);
        }
        trace.Next(7);
        if (long_lived) {
            static thread_local std::vector<u64> handles;
            handles.clear();
            handles.push_back(u64(VkDescriptorSetLayout(layout)));
            for (const auto& write : writes) {
                for (u32 n = 0; n < write.descriptorCount; ++n) {
                    if (write.pBufferInfo) {
                        handles.push_back(u64(VkBuffer(write.pBufferInfo[n].buffer)));
                    } else if (write.pImageInfo) {
                        handles.push_back(u64(VkImageView(write.pImageInfo[n].imageView)));
                        handles.push_back(u64(VkSampler(write.pImageInfo[n].sampler)));
                    }
                }
            }
            if (!StoreLongSet(key_hash, key_check, layout, set, handles)) {
                // FIX-GTS-503: written again once the GPU ran this list.
                long_sets.retired.push_back({ListMark(r.scheduler.CurrentTick() + 1), layout_key, set});
                NoteMark(3, r.scheduler.CurrentTick() + 1);
            }
        } else if (cacheable) s.descriptor_sets.Store(key_hash, descriptor_key, set);
        sets[index] = set;
    }} catch(...) {
        // A partially built immediate draw may already have published earlier sets.
        // Keep its borrowed payload alive until all such writes have been applied.
        if(pending) {
            pending->Flush(vk_device,PendingDescriptorUpdates::Exception);
            if(!updates.empty()) {vk_device.updateDescriptorSets(updates,{});NATIVE_DIAGNOSTIC(++pending->actual_calls);}
        }
        throw;
    }
    if (alloc_diag) descriptor_alloc_metrics.Draw(alloc_kind, alloc_misses);
    if(parallel_binding_capture) {
        if(deferred && pending->staged_rows!=staged_before)NATIVE_DIAGNOSTIC(++pending->logical_draws);
        if(!updates.empty()) {trace.Next(6);vk_device.updateDescriptorSets(updates,{});
            if(pending){NATIVE_DIAGNOSTIC(++pending->actual_calls);NATIVE_DIAGNOSTIC(++pending->logical_draws);NATIVE_DIAGNOSTIC(++pending->immediate_draws);}}
        // FIX-GTS-394: the offsets the worker binds each dynamic set with. A draw with more
        // of them than a packet holds loses that set, and is recorded by the recorder.
        auto& capture=*parallel_binding_capture;
        capture.dynamic_counts={};capture.dynamic_offsets.clear();
        for(u32 index=0;index<sets.size();++index) {
            const auto& offsets=dynamic_offsets[index];
            if(!sets[index] || offsets.empty())continue;
            if(offsets.size()>capture.dynamic_offsets.capacity()-capture.dynamic_offsets.size()) {
                sets[index]=vk::DescriptorSet{};continue;
            }
            capture.dynamic_counts[index]=static_cast<u8>(offsets.size());
            capture.dynamic_offsets.insert(capture.dynamic_offsets.end(),offsets.begin(),offsets.end());
        }
        capture.sets=sets;
        return;
    }
    std::array<vk::DescriptorSet, Shader::Backend::MaxDescriptorSets> bind_run{};
    u32 bind_first = 0, bind_count = 0;
    const auto flush_bind_run = [&] {
        if (!bind_count) return;
        trace.Next(8);
        cmdbuf.bindDescriptorSets(bind_point, pipeline.GetLayout(), bind_first,
                                  vk::ArrayProxy<const vk::DescriptorSet>{bind_count, bind_run.data()}, {});
        if (alloc_diag) { descriptor_bind_sets[alloc_kind] += bind_count; ++descriptor_bind_runs[alloc_kind]; if (bind_count > 1) ++descriptor_bind_multi[alloc_kind]; }
        if (reuse) {
            for (u32 i = 0; i < bind_count; ++i)
                s.binding_commands.NoteSet(bind_first + i, bind_run[i]);
        }
        bind_count = 0;
    };
    // PERF-GTS-371 (SHADGT_ASYNC_DESCRIPTOR_UPDATES=1): a race draw allocates and writes about two
    // new descriptor sets (1,040,164 sets for 514,080 draws in 10 s, 3% reused), each write a
    // driver call on the recorder. The sets are new, so nothing binds them before the binds
    // recorded below: the writes go into the command ring ahead of those binds and are made by
    // the command thread (5 to 7% busy) when it replays them.
    static const bool async_updates = [] {
        const char* env = std::getenv("SHADGT_ASYNC_DESCRIPTOR_UPDATES");
        return env && env[0] == '1';
    }();
    Native::CommitDescriptorBatch(updates,sets,pipeline.PushSet(),by_set,
        [&](const auto& all) {
            trace.Next(6);
            const vk::ArrayProxy<const vk::WriteDescriptorSet> proxy{u32(all.size()), all.data()};
            if (async_updates && cmdbuf.updateDescriptorSets(vk_device, proxy)) {
                NATIVE_DIAGNOSTIC(++stats.descriptor_async_updates);
                return;
            }
            vk_device.updateDescriptorSets(all,{});
        },
        [&](u32 index,const auto& writes) {
            static thread_local std::vector<u64> signature;
            signature.clear();
            bool cacheable = reuse;
            if (reuse) for (const auto& write : writes) {
                if (write.pNext || write.pTexelBufferView ||
                    (bool(write.pBufferInfo) == bool(write.pImageInfo))) {
                    cacheable = false;
                    break;
                }
                signature.push_back(write.dstBinding);
                signature.push_back(write.dstArrayElement);
                signature.push_back(u64(write.descriptorType));
                signature.push_back(write.descriptorCount);
                for (u32 n = 0; n < write.descriptorCount; ++n) {
                    if (write.pBufferInfo) {
                        const auto& info = write.pBufferInfo[n];
                        signature.push_back(u64(VkBuffer(info.buffer)));
                        signature.push_back(info.offset);
                        signature.push_back(info.range);
                    } else {
                        const auto& info = write.pImageInfo[n];
                        signature.push_back(u64(VkSampler(info.sampler)));
                        signature.push_back(u64(VkImageView(info.imageView)));
                        signature.push_back(u64(info.imageLayout));
                    }
                }
            }
            if (cacheable && s.binding_commands.SamePushed(index, signature)) return;
            flush_bind_run();
            trace.Next(2);cmdbuf.pushDescriptorSetKHR(bind_point,pipeline.GetLayout(),index,writes);
            if (cacheable) s.binding_commands.NotePushed(index, signature);
            else if (reuse) s.binding_commands.ForgetSet(index);
        },
        [&](u32 index,vk::DescriptorSet set) {
            if (const auto& offsets = dynamic_offsets[index]; !offsets.empty()) {
                // PERF-GTS-374: the same set with other offsets is another binding.
                flush_bind_run();
                trace.Next(8);
                cmdbuf.bindDescriptorSets(bind_point, pipeline.GetLayout(), index, set,
                    vk::ArrayProxy<const u32>{static_cast<u32>(offsets.size()), offsets.data()});
                if (reuse) s.binding_commands.ForgetSet(index);
                return;
            }
            if (reuse && s.binding_commands.SameSet(index, set)) return;
            if (bind_count && index != bind_first + bind_count) flush_bind_run();
            if (!bind_count) bind_first = index;
            bind_run[bind_count++] = set;
        });
    flush_bind_run();
}

} // namespace Vulkan
