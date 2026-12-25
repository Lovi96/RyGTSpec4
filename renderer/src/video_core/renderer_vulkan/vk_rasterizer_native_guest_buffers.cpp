// REFACTOR-SGT-308: NativeRenderer's guest buffers, snapshots and per-frame ranges, moved from vk_rasterizer_native.cpp.
#include "ryty_gpu/ryty_vr_in_place.h"
#include "common/read_once.h"
#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"

namespace Vulkan {

bool RytyGtsMenuSnapshotsAllowed();

/// PERF-GT7-052 (SHADGT_POLL_FRAME_TEXTURES=0: watched as before): a texture of 256 KB or less in a
/// listed in-place range (GT7's per-frame memory) is checked each frame, not write-watched.
bool NativeRenderer::PolledFrameTexture(VAddr address, u64 size) {
    static const bool enabled = [] {
        const char* env = std::getenv("SHADGT_POLL_FRAME_TEXTURES");
        return !(env && env[0] == '0');
    }();
    if (!enabled || size > 256_KB) {
        return false;
    }
    for (const auto& [begin, end] : InplaceRanges()) {
        if (address >= begin && address + size <= end) {
            return true;
        }
    }
    return InPerFrameMemory(address, size); // FIX-GT7-122: up to its end as seen
}

/// FIX-194: written ranges up to this size have their recently CPU-written pages written back.
constexpr u64 MaxRegionWriteback = 4_MB;

/// FIX-GT7-862 (SHADGT_PERFRAME_LOOK_AGAIN=0: as before)
static bool PerFrameLooksAgain() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_PERFRAME_LOOK_AGAIN");
        return !(env && env[0] == '0');
    }();
    return on;
}

void NativeRenderer::NotePerFrameRange(VAddr address, u64 size) {
    // The unbounded reads end where the per-frame memory does: one that starts in it and ends past
    // its end shows how far it goes now.
    const auto [begin, listed_end] = PerFrameListed();
    const VAddr end = PerFrameEnd();
    const VAddr range_end = address + size;
    if (begin == 0 || address < begin || range_end <= end) {
        return;
    }
    // FIX-GT7-407 (SHADGT_PERFRAME_MAPPED_END=0 off): the memory in one piece with the listed part, when it
    // stops within 64 MB, is the per-frame memory. A compute write past the end seen so far came before any
    // read that showed the new end, made a region there, and merges grew that region out of the per-frame
    // memory, so FIX-GT7-122 never dropped it: ~11,000 protection calls a second for the rest of the race.
    static const bool mapped_end = [] {
        const char* env = std::getenv("SHADGT_PERFRAME_MAPPED_END");
        return !(env && env[0] == '0');
    }();
    static u64 looked = 0; // the frame of the last look that changed nothing; the recorder's
    if (mapped_end && address < listed_end + 64_MB && (looked == 0 || frame > looked + 90)) {
        const VAddr limit = listed_end + 64_MB;
        // The answers stop at each 16 KB view: walked from the end known to where nothing follows.
        VAddr mapped = end;
        while (mapped <= limit) {
            const VAddr next = r.memory->MappedAreaEnd(mapped, limit + 1);
            if (next <= mapped) break;
            mapped = next;
        }
#ifdef RYGT_VR_DEV
        if (static const char* const hole = std::getenv("RYGT_TEST_PERFRAME_HOLE"); hole) { // FIX-GT7-862: as if not mapped yet, for so many frames
            static const u64 until = frame + std::strtoull(hole, nullptr, 10);
            if (frame < until) mapped = end;
        }
#endif
        // FIX-GT7-862: the game maps it in blocks of 2 MB on several threads. What it asks for may lie in a block that came before
        // the one in front of it. It belongs to this memory all the same: a region made there grew over its neighbours, half of the
        // culling's tables were in it (150 pages back a job, half the pictures, one start of a hundred at SUGO), and when the end
        // was known at last, what was written went to the per-frame copy while reads still took the region.
        if (address >= mapped && PerFrameLooksAgain()) {
            for (VAddr next = address; next <= limit;) {
                next = r.memory->MappedAreaEnd(next, limit + 1);
                if (next <= mapped) break;
                mapped = next;
            }
            mapped = std::min(mapped, limit);
        }
        if (mapped > end && mapped <= limit && address < mapped) {
            g_per_frame_end.store(mapped, std::memory_order_relaxed);
            LOG_WARNING(Render_Vulkan, "FIX-GT7-407: GT7's per-frame memory is mapped to {:#x} (was {:#x}); asked {:#x}+{:#x}",
                        mapped, end, address, size);
            return;
        }
        looked = frame;
        static std::atomic<u32> told{};
        if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
            LOG_WARNING(Render_Vulkan, "FIX-GT7-407: {:#x}+{:#x} past GT7's per-frame memory ({:#x}); mapped to {:#x}, end kept",
                        address, size, end, mapped);
        }
    }
    if (address >= end) {
        return;
    }
    if (range_end > listed_end + 64_MB || r.memory->MappedAreaEnd(address, range_end) < range_end) {
        static std::atomic<u32> refused{};
        if (refused.fetch_add(1, std::memory_order_relaxed) < 8) {
            LOG_WARNING(Render_Vulkan,
                        "FIX-GT7-122: range {:#x}+{:#x} goes past GT7's per-frame memory "
                        "({:#x}-{:#x}, listed to {:#x}) but is not taken as its end",
                        address, size, begin, end, listed_end);
        }
        return;
    }
    g_per_frame_end.store(range_end, std::memory_order_relaxed);
    static std::atomic<u32> logged{};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 20) {
        LOG_WARNING(Render_Vulkan,
                    "FIX-GT7-122: GT7's per-frame memory reaches {:#x} (listed to {:#x}): "
                    "written ranges up to there stay in guest memory",
                    range_end, listed_end);
    }
}

void NativeRenderer::NotePerFrameRegion(const Region& region) {
    // A region inside the per-frame memory (made before its end was known, or grown there from
    // one made then) goes, with the other regions inside it: the ranges there are then bound in
    // guest memory, as in listed ranges. Not while a draw or dispatch binds: an earlier binding
    // of the same work would still name the dropped region's buffer and its writes would be lost
    // (FIX-GT7-090's case); this one binds the region as before, and the regions go before the
    // next work binds anything. A region reaching out of the per-frame memory stays (its bytes
    // outside it exist only there).
    const VAddr begin = PerFrameListed().first;
    // FIX-GT7-862: one that reaches past the end known so far shows that the memory goes on, if it does.
    if (begin != 0 && region.begin >= begin && region.end > PerFrameEnd() && PerFrameLooksAgain()) {
        NotePerFrameRange(region.end - 1, 1);
    }
#ifdef RYGT_VR_DEV
    if (static u32 told = 0; begin != 0 && region.end > begin && region.begin < PerFrameEnd() && told < 400) { // FIX-GT7-862
        if (++told % 20 == 1) {
            std::fprintf(stderr, "[per-frame] region %llx-%llx, memory %llx-%llx, frame %llu, due %d\n", (unsigned long long)region.begin,
                         (unsigned long long)region.end, (unsigned long long)begin, (unsigned long long)PerFrameEnd(), (unsigned long long)frame,
                         int(per_frame_drop_due));
        }
    }
#endif
    if (begin != 0 && region.begin >= begin && region.end <= PerFrameEnd()) {
        per_frame_drop_due = true;
    }
}

void NativeRenderer::DropDuePerFrameRegions() {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::PerFrameDrops}; // DIAG-SGT-023
    if (!per_frame_drop_due) {
        return;
    }
    per_frame_drop_due = false;
    const VAddr begin = PerFrameListed().first;
    const VAddr end = PerFrameEnd();
    // At most 32 drops a session (past that the regions stay, as before), one in 120 frames at
    // most: a region made again at once (a write there that can't be bound in guest memory makes
    // one) must not use them all up in a loop.
    static u32 drops = 0; // the recorder, with `mutex` held
    if (drops >= 32 || (drops != 0 && frame < per_frame_drop_frame + 120)) {
        static bool logged_limit = false, logged_soon = false;
        if (drops >= 32 && !logged_limit) {
            logged_limit = true;
            LOG_WARNING(Render_Vulkan, "FIX-GT7-122: regions in GT7's per-frame memory dropped 32 "
                                       "times; they stay from now on");
        } else if (drops < 32 && !logged_soon) {
            logged_soon = true;
            LOG_WARNING(Render_Vulkan, "FIX-GT7-122: a region in GT7's per-frame memory came back "
                                       "within 120 frames of a drop; left until then");
        }
        return;
    }
    std::vector<std::pair<VAddr, VAddr>> inside;
    for (const auto& [base, region] : regions) {
        if (region.begin >= begin && region.end <= end) {
            inside.emplace_back(region.begin, region.end);
        }
    }
    if (inside.empty()) {
        return;
    }
    ++drops;
    per_frame_drop_frame = frame;
    u32 dropped = 0;
    for (const auto& [from, to] : inside) {
        dropped += DropRegionsOver(from, to - from); // the region and the mirrors over it
    }
    ++buffer_generation;      // OPT-003
    Native::MemoCountNow(Native::MemoMoveHard); // FEAT-SGT-084
        ++buffer_hard_generation; // PERF-GT7-047
    LOG_WARNING(Render_Vulkan,
                "FIX-GT7-122: {} regions in GT7's per-frame memory {:#x}-{:#x} dropped ({} with "
                "the mirrors over them; one at {:#x}-{:#x}); {} times so far",
                inside.size(), begin, end, dropped, inside.front().first, inside.front().second,
                drops);
}

bool NativeRenderer::WritebackRaceDiag() {
    static const bool on = [] {
        const char* env = Common::DiagEnv("SHADGT_DIAG_WRITEBACK_RACE");
        return env && env[0] == '1';
    }();
    return on;
}

u64 NativeRenderer::SnapshotBelow() {
    static const u64 below = [] {
        const char* env = std::getenv("SHADGT_NATIVE_SNAPSHOT_BELOW");
        // FIX-SGT-161: 64 KiB, was 1 MiB. GT Sport's car menus bind read-only buffers of
        // 0.2-0.6 MiB (the car's data) hundreds of times a frame; each bind was copied again:
        // 217-255 MB a frame over PCIe (~3 GB/s) and the CPU copying it, menus at ~35 fps.
        // Above 64 KiB they use their video-memory mirror: 29 MB copied, 60 fps, no glitches.
        return env && *env ? std::strtoull(env, nullptr, 0) : u64{64_KB};
    }();
    // Race/replay buffers can depend on GPU writes not visible to a CPU snapshot.
    // The native session guard also covers attract replays using cached menu scripts.
    return RytyGtsMenuSnapshotsAllowed() ? below : 0;
}

// DIAG-GTS-524 (SHADGT_DIAG_INPLACE_BYTES=1): every 5 s, the bytes GuestBuffer bound per frame by
// kind (guest memory read or written in place over PCIe, copied to upload memory, a video-memory
// region, a vertex mirror) and the in-place ranges that took the most, by 1 MiB. GT7's GPU sat at
// 95% busy at 32 W while reading 6-9 GB/s over PCIe. These are bound sizes, not bytes the shaders
// read: a range bound once a frame and read in part still counts whole.
namespace {
thread_local bool g_inplace_diag_snapshot = false;
bool InPlaceDiagOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_DIAG_INPLACE_BYTES");
        return env && env[0] == '1';
    }();
    return on;
}
} // namespace

// DIAG-SGT-003 (SHADGT_DIAG_BIND_SPLIT=1): guest memory bound two ways within two frames, through a
// video-memory region by some work and in place (imported view or the D3 page-table path) by
// other work, at least one of them writing. GT7's GPU culling lost its depth pyramid that way
// (FIX-GTS-520): its writer and reader saw different copies, and scenery dropped out until a
// restart. Logged once per 64 KiB granule a minute, with the shader that bound it (0 when not a
// shader buffer), and counted every 5 s.

static void NoteBoundBytes(VAddr address, u64 size, bool write, int kind, u64 frame, int miss = 0) {
    // kind: 0 read in place, 1 written in place, 2 upload copy, 3 region, 4 mirror
    static std::mutex mutex;
    static u64 bytes[5]{}, calls[5]{};
    static u64 miss_bytes[7]{}; // in-place reads of vertex/index ranges, by g_mirror_miss
    static std::unordered_map<u64, std::array<u64, 3>> ranges; // MiB -> bytes, calls, writes
    static u64 first_frame = ~u64{0};
    static auto since = std::chrono::steady_clock::now();
    std::scoped_lock lock{mutex};
    if (first_frame == ~u64{0}) first_frame = frame;
    bytes[kind] += size;
    ++calls[kind];
    if (kind == 0 && miss > 0 && miss < 7) miss_bytes[miss] += size;
    if (kind <= 1) {
        auto& range = ranges[address >> 20];
        range[0] += size;
        ++range[1];
        range[2] += write;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - since < std::chrono::seconds{5}) return;
    const double frames = double(std::max<u64>(1, frame - first_frame));
    std::vector<std::pair<u64, std::array<u64, 3>>> top(ranges.begin(), ranges.end());
    std::ranges::sort(top, [](const auto& a, const auto& b) { return a.second[0] > b.second[0]; });
    std::string list;
    for (size_t i = 0; i < std::min<size_t>(top.size(), 8); ++i) {
        const auto& [mib, v] = top[i];
        list += fmt::format(" {:#x}: {:.1f} MB/frame in {:.0f} binds{}{};", mib << 20,
                            double(v[0]) / frames / 1e6, double(v[1]) / frames,
                            v[2] ? " (written)" : "", ListedInPlace(mib << 20, 1_MB) ? " (listed)" : "");
    }
    LOG_INFO(Render_Vulkan,
             "DIAG-GTS-524: {:.0f} frames; MB bound per frame: in place read {:.1f} written {:.1f}, "
             "upload copy {:.1f}, region {:.1f}, mirror {:.1f}; in-place binds per frame {:.0f}; "
             "vertex/index in place, MB per frame: off or over 64 MB {:.1f}, refresh refused {:.1f}, "
             "first sighting {:.1f}, seen this frame {:.1f}, rewritten memory {:.1f}, queued {:.1f}; "
             "top in-place ranges:{}",
             frames, double(bytes[0]) / frames / 1e6, double(bytes[1]) / frames / 1e6,
             double(bytes[2]) / frames / 1e6, double(bytes[3]) / frames / 1e6,
             double(bytes[4]) / frames / 1e6, double(calls[0] + calls[1]) / frames,
             double(miss_bytes[1]) / frames / 1e6, double(miss_bytes[2]) / frames / 1e6,
             double(miss_bytes[3]) / frames / 1e6, double(miss_bytes[4]) / frames / 1e6,
             double(miss_bytes[5]) / frames / 1e6, double(miss_bytes[6]) / frames / 1e6, list);
    std::fill(std::begin(miss_bytes), std::end(miss_bytes), 0);
    std::fill(std::begin(bytes), std::end(bytes), 0);
    std::fill(std::begin(calls), std::end(calls), 0);
    ranges.clear();
    first_frame = frame;
    since = now;
}

static void WaitForTick(Scheduler& scheduler, u64 tick) { // FIX-GT7-459
    scheduler.Wait(tick);
}

PerFrameCopies* NativeRenderer::FrameShadow(VAddr address) {
    if (PerFrameShadow::Mode() == 0) return nullptr;
    const VAddr begin = PerFrameListed().first;
    if (begin == 0 || address < begin || address >= PerFrameEnd()) return nullptr;
    // Never freed: submitted work may still read it when the game quits.
    static PerFrameCopies* const shadow = [&] {
        const char* env = std::getenv("SHADGT_GT7_FRAME_COPY_THREAD"); // PERF-GT7-304, 0: the recorder copies
        auto* const made = new PerFrameCopies(begin, [&] {
            return new PerFrameShadow(r.instance, begin, env && env[0] == '0' ? nullptr : r.scheduler.CommandThreadRing(), r.scheduler,
                                      *r.scheduler.GetWorkSemaphore(), WaitForTick);
        });
        static Semaphore* const gpu = r.scheduler.GetWorkSemaphore(); // DIAG-GT7-460
        CardWrites::g_done_tick = [] { // a lost device may say that all is done, or more
            const u64 done = gpu->KnownGpuTick();
            return done + 1 < gpu->CurrentTick() ? done : 0;
        };
        CardWrites::g_copy_begin = begin;
        CardWrites::g_copy_size = made->Mapped().size();
        CardWrites::g_copy = made->Mapped().data();
        return made;
    }();
    return shadow;
}

/// PERF-GT7-769: per-frame memory the graphics list reads where it is: the frame is held back.
void NativeRenderer::NoteNotCopied(VAddr address, u64 size) {
    if (in_async) return;
    RytyVr::Early::Note(RytyVr::Early::NoCopy);
#ifdef RYGT_VR_DEV
    static std::map<std::array<u64, 3>, u64> told;
    if (told.size() < 60 && ++told[{g_bind_hash, size, u64(RytyVr::Early::g_dispatch)}] == 1) {
        std::fprintf(stderr, "[early] not copied: %llx+%llx, %s, bound last %llx, frame %llu\n", (unsigned long long)address, (unsigned long long)size,
                     RytyVr::Early::g_dispatch ? "a dispatch" : "a draw", (unsigned long long)g_bind_hash, (unsigned long long)frame);
    }
#endif
}

PerFrameShadow* NativeRenderer::RewrittenShadow(VAddr address) {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_GT7_MESH_COPY");
        return env && env[0] == '1';
    }();
    if (!on || PerFrameShadow::Mode() == 0) return nullptr;
    static std::vector<std::pair<VAddr, PerFrameShadow*>> windows; // recorder's thread only; never freed, as above
    const VAddr begin = Common::AlignDown(address, u64{64} << 20);
    for (const auto& [at, shadow] : windows) {
        if (at == begin) return shadow;
    }
    if (windows.size() >= 4) return nullptr;
    windows.emplace_back(begin, new PerFrameShadow(r.instance, begin, r.scheduler.CommandThreadRing(), r.scheduler,
                                                   *r.scheduler.GetWorkSemaphore(), WaitForTick));
    return windows.back().second;
}

std::optional<std::pair<vk::Buffer, u64>> NativeRenderer::GuestBuffer(VAddr address, u64 size,
                                                                      bool write, bool mirror,
                                                                      bool copy_small) {
    if (size == 0) {
        return std::nullopt;
    }
    NoteGraphicsUse(address, size); // PERF-GT7-318
    if (write) {
        SnapshotLease::MarkUnsafe(address, size, 16);
        NoteGpuWrite(frame, address, size); // PERF-SGT-247
    }
    PhaseClock guest_clock{stats.guest_buffer_ns}; // NAT-145
    NATIVE_DIAGNOSTIC(++stats.guest_buffer_calls);
    Ctx().last_mirror = nullptr; // OPT-004
    if (auto* shadow = FrameShadow(address)) { // PERF-GT7-303
        if (write) {
            if (const auto found = shadow->Write(address, size, frame)) {
                DropGathers(address, size);
                DropMirrors(address, size);
                Ctx().last_bound = Bound::InPlace;
                Ctx().memo_kind = MemoKind::None;
                return found;
            }
        } else if (!RegionOver(address, size)) {
            if (const auto found = shadow->Read(address, size, frame)) {
                Ctx().last_bound = Bound::InPlace;
                Ctx().memo_kind = MemoKind::None;
                return found;
            }
            NoteNotCopied(address, size);
        }
    }
    // OPT-003: the range's last result, when nothing it depends on changed.
    // PERF-SGT-462: a lookup that copies a small buffer keeps its own results (the region that
    // held it instead), under the flags nothing else asks for: a written mirror. The same range
    // remembered as read in place would otherwise answer for it.
    copy_small = copy_small && !write && !mirror;
    // PERF-SGT-467
    if (copy_small && !BindSplitDiagOn() && !InPlaceDiagOn() && !RegionOver(address, size)) {
        NotePerFrameRange(address, size);
        Ctx().last_bound = Bound::InPlace;
        Ctx().memo_kind = MemoKind::None;
        return SnapshotRange(address, size);
    }
    const u32 flags = copy_small ? 3u : u32(write) | (u32(mirror) << 1);
    const std::array<u64, 3> memo_key{address, size, flags};
    // PERF-SGT-120: GT7 binds nearly the same ranges in nearly the same order every frame (92-95%
    // of calls are the next one of the frame before's). The frame before's results are read in
    // order (the prefetcher sees it coming); a range out of order is found again through a small
    // index. Only then the hashed memo: a cache miss each, and with about 10,000 ranges a frame
    // in 16384 slots, half of them held another range.
    const bool order_on = BufferOrderOn();
    BufferMemo* order_entry = nullptr;
    if (order_on) {
        auto& c = Ctx();
        const size_t n = c.order_last.size();
        for (size_t ahead = 0; ahead <= 8 && c.order_cursor + ahead < n; ++ahead) {
            BufferMemo& e = c.order_last[c.order_cursor + ahead];
            if (e.Matches(address, size, flags)) {
                order_entry = &e;
                c.order_cursor += ahead + 1;
                break;
            }
        }
        if (!order_entry && !c.order_index.empty()) {
            const u32 at = c.order_index[BufferOrderHash(memo_key) & (c.order_index.size() - 1)];
            if (at < n && c.order_last[at].Matches(address, size, flags)) {
                order_entry = &c.order_last[at];
                c.order_cursor = size_t(at) + 1;
            }
        }
    }
    if (order_entry) {
        // PERF-GT7-421: the ranges due after this one, and what the next one's result hangs on.
        auto& c = Ctx();
        const size_t n = c.order_last.size(), at = c.order_cursor;
        if (at + 3 < n) {
            _mm_prefetch(reinterpret_cast<const char*>(&c.order_last[at + 3]), _MM_HINT_T0);
            const BufferMemo& due = c.order_last[at + 1];
            if (const Region* const region = due.RegionOf()) {
                _mm_prefetch(reinterpret_cast<const char*>(&region->dirty_pages), _MM_HINT_T0);
            } else if (const Mirror* const mirror_due = due.MirrorOf()) {
                _mm_prefetch(reinterpret_cast<const char*>(&mirror_due->begin), _MM_HINT_T0);
                _mm_prefetch(reinterpret_cast<const char*>(&mirror_due->dirty_pages), _MM_HINT_T0);
                _mm_prefetch(reinterpret_cast<const char*>(&mirror_due->used_frame), _MM_HINT_T0);
            }
        }
        if (c.order_now.size() + 3 < c.order_now.capacity()) {
            _m_prefetchw(c.order_now.data() + c.order_now.size() + 2);
        }
    }
    BufferMemo* memo_at = order_entry;
    if (!memo_at) {
        const u64 slot = NextMemoEnabled() ? MemoHash(memo_key.data(), memo_key.size(), 0)
                                          : XXH3_64bits(memo_key.data(), sizeof(memo_key));
        const size_t memo_slot = slot & (Ctx().buffer_memos.size() - 1);
        memo_at = &Ctx().buffer_memos[memo_slot];
        {
            // PERF-GT7-423: a frame with mirrors comes after one without: their ranges are found here, in the
            // order of the frame before that.
            auto& c = Ctx();
            c.buffer_memo_order.Seen(u32(memo_slot));
            _mm_prefetch(reinterpret_cast<const char*>(&c.buffer_memos[c.buffer_memo_order.Expected(2)]), _MM_HINT_T0);
        }
    }
    BufferMemo& memo = *memo_at;
    // PERF-GT7-047 (Will Scarlett): unrelated region/mirror changes do not
    // invalidate owned-range memos. In-place reads still take the full lookup.
    if (memo.Matches(address, size, flags) && memo.generation != buffer_generation) {
        static const bool revalidate = [] {
            const char* env = std::getenv("SHADGT_NATIVE_BUFFER_REVALIDATE");
            return !(env && env[0] == '0');
        }();
        const std::pair<VAddr, VAddr> range{address, address + size};
        // FIX-GTS-520: never for a range in the listed in-place ranges or GT7's per-frame memory.
        // There the same addresses are bound in place for some work and through a region for
        // other work, and regions come and go every frame (FIX-GT7-122). A revalidated memo kept
        // one binding while the range had moved to the other: GT7's GPU culling then read its
        // depth pyramid (cs 0xebdbf166 -> 0xaca0d43e, 0x1020000f00) from a copy that its writer no
        // longer updated, and scenery dropped out every other culling run until a restart.
        // SHADGT_NATIVE_BUFFER_REVALIDATE=0 removed it. GT Sport lists no such ranges.
        const bool listed = ListedInPlace(address, size);
        if (revalidate && !listed && (memo.RegionOf() || memo.MirrorOf()) &&
            memo.hard_generation == buffer_hard_generation &&
            buffer_log.Seq() - memo.log_seq <= 64 &&
            buffer_log.Untouched(memo.log_seq, {&range, 1})) {
            memo.generation = buffer_generation;
            memo.log_seq = buffer_log.Seq();
        }
    }
    if (memo.generation == buffer_generation && memo.Matches(address, size, flags)) {
        Region* const memo_r = memo.RegionOf(); // PERF-SGT-018
        Mirror* const memo_m = memo.MirrorOf();
        if (memo_r || memo_m) {
            SortRegionWrites(); // CPU writes since: pages to copy in (may drop a mirror)
        }
        const bool mirror_allowed = memo.generation == buffer_generation &&
            (!memo_m || MirrorOutsideCpuStacks(memo_m->begin, memo_m->end));
        const bool fresh =
            mirror_allowed && memo.generation == buffer_generation &&
            (!memo_r || (memo_r->dirty_pages.empty() && !memo_r->HeldOver(address, size))) && // PERF-GT7-720
            (!memo_m || (memo_m->dirty_pages.empty() && (!in_async || r.scheduler.IsFree(memo_m->filled)))); // FIX-GT7-778
        if (fresh) {
            if (memo_r) {
                NATIVE_DIAGNOSTIC(++stats.region_binds);
            } else if (memo_m) {
                NATIVE_DIAGNOSTIC(++stats.mirror_binds);
                memo_m->used_frame = frame;
            }
            Ctx().last_bound = memo.BoundAs();
            if (RytyVr::InPlaceWatch::g_on && Ctx().last_bound == Bound::InPlace) RytyVr::InPlaceWatch::Note(address, size, 2); // DIAG-GT7-762
            Ctx().last_mirror = memo_m; // OPT-004
            NATIVE_DIAGNOSTIC(++stats.buffer_memo_hits);
            if (BindSplitDiagOn() && Ctx().last_bound != Bound::Mirror) { // DIAG-SGT-003
                NoteBindSplit(address, size,
                              Ctx().last_bound == Bound::Region ? (write ? BindRegionWrite : BindRegionRead)
                              : write                     ? BindInPlaceWrite
                                                          : BindInPlaceRead,
                              frame, g_bind_hash);
            }
            if (InPlaceDiagOn()) { // DIAG-GTS-524
                NoteBoundBytes(address, size, write,
                               Ctx().last_bound == Bound::InPlace  ? (write ? 1 : 0)
                               : Ctx().last_bound == Bound::Region ? 3
                                                             : 4,
                               frame);
            }
            if (order_on) Ctx().order_now.push_back(memo); // PERF-SGT-120
            return std::pair{memo.buffer, memo.Offset()};
        }
    }
    Ctx().memo_kind = MemoKind::None;
    Ctx().memo_region = nullptr;
    Ctx().memo_mirror = nullptr;
    g_inplace_diag_snapshot = false; // DIAG-GTS-524
    g_mirror_miss = 0;
    if (write && RytyVr::InPlaceWatch::g_on) RytyVr::InPlaceWatch::Written(address, size); // DIAG-GT7-762
    if (RytyVr::InPlaceWatch::g_on) RytyVr::InPlaceWatch::g_bound = {g_bind_hash, address, size, GpuWroteLately(frame, address, size)};
    const auto result = GuestBufferLookup(address, size, write, mirror, copy_small);
    if (result && BindSplitDiagOn() && Ctx().last_bound != Bound::Mirror &&
        !(Ctx().last_bound == Bound::InPlace && g_inplace_diag_snapshot)) { // DIAG-SGT-003
        NoteBindSplit(address, size,
                      Ctx().last_bound == Bound::Region ? (write ? BindRegionWrite : BindRegionRead)
                      : write                     ? BindInPlaceWrite
                                                  : BindInPlaceRead,
                      frame, g_bind_hash);
    }
    if (result && InPlaceDiagOn()) {
        NoteBoundBytes(address, size, write,
                       Ctx().last_bound == Bound::InPlace  ? (g_inplace_diag_snapshot ? 2 : write ? 1 : 0)
                       : Ctx().last_bound == Bound::Region ? 3
                                                     : 4,
                       frame, mirror ? g_mirror_miss : 0);
    }
    if (result && Ctx().memo_kind == MemoKind::Mirror) {
        Ctx().last_mirror = Ctx().memo_mirror; // OPT-004
    }
    if (result && Ctx().memo_kind != MemoKind::None && result->second <= BufferMemo::OffsetMask) {
        // PERF-SGT-018: a mirror's pointer only when the lookup's kind says mirror, a region's only
        // for a region, as the two separate fields held them.
        Region* const keep_region = Ctx().memo_region;
        Mirror* const keep_mirror = keep_region ? nullptr : Ctx().memo_mirror;
        memo = BufferMemo{
            .address = address,
            .size = size,
            .generation = buffer_generation,
            .hard_generation = buffer_hard_generation,
            .log_seq = buffer_log.Seq(),
            .buffer = result->first,
            .offset_meta = BufferMemo::Pack(result->second, flags, Ctx().last_bound, keep_region,
                                            keep_mirror),
            .owner = keep_region ? static_cast<void*>(keep_region)
                                 : static_cast<void*>(keep_mirror),
        };
        if (order_on) Ctx().order_now.push_back(memo); // PERF-SGT-120
    } else if (order_on) {
        // PERF-SGT-120: not memoized: the key alone keeps the order; it never passes as fresh
        // (no owner to revalidate, a generation never reached).
        Ctx().order_now.push_back(BufferMemo{.address = address, .size = size,
                                             .offset_meta = BufferMemo::Pack(0, flags, Bound::InPlace,
                                                                             nullptr, nullptr)});
    }
    return result;
}

// PERF-SGT-120 (on by default; SHADGT_NATIVE_BUFFER_ORDER=0 turns it off). GT7 Tokyo replay,
// Release ThinLTO+PGO under nsys, chase cam, 2 s A/B: the recorder 14.58 -> 13.49 ms a frame
// (-7.5%), GuestBuffer's share of it 17.8% -> 10.8%, memo hits 44-65% -> 92-95%.
bool NativeRenderer::BufferOrderOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_NATIVE_BUFFER_ORDER");
        return !(env && env[0] == '0');
    }();
    return on;
}

u64 NativeRenderer::BufferOrderHash(const std::array<u64, 3>& key) {
    // Cheap: three multiplies; the index only needs to spread the ranges.
    u64 h = key[0] * 0x9E3779B97F4A7C15ull;
    h ^= (key[1] + 0x632BE59BD9B4E019ull) * 0xC2B2AE3D27D4EB4Full;
    h ^= (key[2] + 1) * 0x165667B19E3779F9ull;
    return h ^ (h >> 29);
}

void NativeRenderer::BufferOrderFrame() {
    if (!BufferOrderOn()) return;
    auto& c = Ctx();
    c.order_last.swap(c.order_now);
    c.order_now.clear();
    c.order_now.reserve(c.order_last.size() + c.order_last.size() / 4);
    c.order_cursor = 0;
    // 4 slots a range (at most 2^20); 4 bytes each, so 65536 slots are 256 KB.
    const size_t want = std::bit_ceil(std::max<size_t>(c.order_last.size() * 4, 4096));
    const size_t slots = std::min<size_t>(want, size_t{1} << 20);
    c.order_index.assign(slots, ~0u);
    for (u32 i = u32(c.order_last.size()); i-- > 0;) { // the first place of a range wins
        const auto& e = c.order_last[i];
        const std::array<u64, 3> key{e.address, e.size, e.Flags()};
        c.order_index[BufferOrderHash(key) & (slots - 1)] = i;
    }
}

// PERF-GTS-365: a gather from before a GPU write is stale where it overlaps it. Only those are
// dropped: clearing them all at every written binding made the list gather again and again. The
// scan starts the largest gather's size below the write: nothing starting earlier reaches it.
// FIX-SGT-282: page-table writes and write-backs drop them too, not only bound writes (a merged
// gather of ~100 MB is more likely to meet one).
void NativeRenderer::DropGathers(VAddr address, u64 size) {
    auto& gathers = Ctx().stream.gathers;
    if (gathers.empty() || size == 0) {
        return;
    }
    const u64 end = address + size;
    const u64 from = address > Ctx().stream.gather_max ? address - Ctx().stream.gather_max : 0;
    for (auto it = gathers.lower_bound({from, 0}); it != gathers.end() && it->first.first < end;) {
        if (it->first.first + it->first.second > address) {
            it = gathers.erase(it);
        } else {
            ++it;
        }
    }
}

std::optional<std::pair<vk::Buffer, u64>> NativeRenderer::GuestBufferLookup(VAddr address, u64 size,
                                                                            bool write,
                                                                            bool mirror,
                                                                            bool copy_small) {
    if (write) {
        SnapshotLease::MarkUnsafe(address, size, 16); // GuestBuffer has noted the write (PERF-GT7-721)
    }
    if (write) {
        DropGathers(address, size); // PERF-GTS-365
    }
    Ctx().last_bound = Bound::Region;
    NotePerFrameRange(address, size); // FIX-GT7-122
    // PERF-SGT-462: a small read-only shader buffer the binding found untouched by GPU work
    // lately (SmallBufferCopyBytes) is copied now. Before the listed ranges: GT7's per-frame
    // memory is listed, and nearly all of these buffers lie there. Never over a region, whose
    // bytes may be newer than guest memory's.
    if (copy_small && !RegionOver(address, size)) {
        Ctx().last_bound = Bound::InPlace;
        g_inplace_diag_snapshot = true; // DIAG-GTS-524
        return SnapshotRange(address, size);
    }
    // FIX-SGT-004 (SHADGT_LISTED_IN_PLACE=0: as before): a range in the listed in-place ranges is
    // bound in guest memory even when a region reaches over it. Writes there never made a region,
    // but reads took any region over them: a neighbour's region grown over the list (PERF-GTS-369's
    // room past the end, or a read reaching into a small region) left GT7's GPU culling writing its
    // depth pyramid and visibility states in place (cs 0xebdbf166, 0xc959ee53 at 0x1020235600 and
    // 0x1020407f00) while its visibility test (cs 0xaca0d43e) read a region copy the writers no
    // longer updated. Scenery, the ground or the shadows went missing for single frames, every few
    // frames, until a restart (DIAG-SGT-003). GT7's moving per-frame memory keeps FIX-GT7-122's
    // handling; GT Sport lists no ranges.
    static constinit Common::ReadOnce<bool> listed_only_once;
    const bool listed_only = listed_only_once([] {
        const char* env = std::getenv("SHADGT_LISTED_IN_PLACE");
        return !(env && env[0] == '0');
    });
    if (listed_only && std::ranges::any_of(InplaceRanges(), [&](const auto& range) {
            return address < range.second && address + size > range.first;
        })) {
        if (auto* direct = r.buffer_cache.GetDirectMemory()) {
            std::optional<std::pair<const VideoCore::Buffer*, u64>> found;
            if (direct->EnsureImported(address, size)) {
                found = direct->FindBuffer(address, size);
            }
            // FIX-SGT-014: no view holds the whole binding (GT7's rain: 77-85 MB from
            // 0x101d8d9490 through the culling block): one alias over it, not a region.
            if (!found) {
                found = direct->FindOrImportSpan(address, size);
            }
            if (found) {
                Ctx().last_bound = Bound::InPlace;
                if (!write && !in_async) RytyVr::Early::Note(RytyVr::Early::Listed);
                if (write) {
                    DropMirrorsCardWrites(address, size); // NAT-150: the GPU writes guest memory there
                } else if (!mirror) {
                    Ctx().memo_kind = MemoKind::InPlace; // OPT-003
                }
                if (write) Ctx().memo_kind = MemoKind::InPlace;
                return std::pair{found->first->Handle(), found->second};
            }
        }
    }
    // NAT-114: ranges in (or reaching into) a region use it.
    if (Region* region = RegionOver(address, size)) {
        NotePerFrameRegion(*region); // FIX-GT7-122: dropped before the next work binds
        if (address < region->begin || address + size > region->end) {
            region = MakeRegion(address, size, write);
            if (!region && RegionOver(address, size)) {
                // The failed merge left GPU-authoritative bytes in an overlapping region.
                // A direct guest-memory fallback would observe or overwrite stale data.
                return std::nullopt;
            }
        }
        if (region) {
            RefreshRegionAfterSide(*region, address, size);
            NATIVE_DIAGNOSTIC(++stats.region_binds);
            Ctx().memo_kind = MemoKind::Region; // OPT-003
            Ctx().memo_region = region;
            return std::pair{vk::Buffer{Handle<VkBuffer_T>(region->buffer->NativeHandle())},
                             u64{address - region->begin}};
        }
    }
    // NAT-144: every range shaders write lives in video memory (a region), not in guest memory
    // over PCIe (the GPU was 85% busy waiting on PCIe, 55% with this; the race went from 25 to
    // 33-39 FPS). What the GPU writes there doesn't reach guest memory: GT Sport's CPU doesn't
    // read it back (the old renderer runs with buffer readbacks off too); small render targets
    // still go back (NAT-112). SHADGT_NATIVE_WRITE_REGIONS=0: written ranges in guest memory.
    static const bool write_regions = [] {
        const char* env = std::getenv("SHADGT_NATIVE_WRITE_REGIONS");
        return !(env && env[0] == '0');
    }();
    // FIX-150: GT Sport's small buffers from 0xf000000000 up are ones the GPU writes for the CPU
    // to read back (in a region the CPU never saw them: no rain drops on the windshield); written
    // ranges there stay in guest memory. SHADGT_NATIVE_INPLACE_FROM=<hex address> moves the limit
    // (ffffffffffffffff: every written range gets a region, as before).
    const VAddr inplace_from = NativeInplaceFrom();
    // FIX-172 (diagnosis, SHADGT_NATIVE_INPLACE_RANGES=<hex address>+<hex size>,...): written
    // ranges meeting one of these stay in guest memory too.
    const auto& inplace_ranges = NativeInplaceRanges();
    const bool listed_in_place = std::ranges::any_of(inplace_ranges, [&](const auto& range) {
        return address < range.second && address + size > range.first;
    }) || ListedInPlace(address, size); // FIX-GT7-122: per-frame memory too
    if (write && write_regions && size <= 256_MB && address < inplace_from && !listed_in_place) {
        if (Region* region = MakeRegion(address, size, true)) {
            NATIVE_DIAGNOSTIC(++stats.region_binds);
            Ctx().memo_kind = MemoKind::Region; // OPT-003
            Ctx().memo_region = region;
            return std::pair{vk::Buffer{Handle<VkBuffer_T>(region->buffer->NativeHandle())},
                             u64{address - region->begin}};
        }
    }
    // FIX-170 (diagnosis, SHADGT_NATIVE_SNAPSHOT_BELOW=<bytes>): small read-only shader buffers
    // (constants) are copied when the draw is recorded instead of read in place by the GPU later.
    if (!mirror && !write && size <= SnapshotBelow()) {
        Ctx().last_bound = Bound::InPlace;
        g_inplace_diag_snapshot = true; // DIAG-GTS-524
        return SnapshotRange(address, size);
    }
    if (mirror && !write) {
        if (const auto mirrored = MirrorBuffer(address, size)) {
            Ctx().last_bound = Bound::Mirror; // NAT-150
            return mirrored;
        }
        // PERF-GT7-307: a mesh in memory the game rewrites gets no mirror; each shadow pass read it over PCIe.
        if ((g_mirror_miss == 4 || g_mirror_miss == 5) && size <= PerFrameShadow::MaxRange &&
            !RegionOver(address, size) && !GpuWroteLately(frame, address, size)) {
            if (auto* shadow = RewrittenShadow(address)) {
                if (const auto found = shadow->Read(address, size, frame)) {
                    Ctx().last_bound = Bound::InPlace;
                    Ctx().memo_kind = MemoKind::None;
                    return found;
                }
            }
        }
    }
    Ctx().last_bound = Bound::InPlace;
    if (write) {
        DropMirrorsCardWrites(address, size); // NAT-150: the GPU writes guest memory there
    }
    if (auto* direct = r.buffer_cache.GetDirectMemory();
        direct && direct->EnsureImported(address, size)) {
        if (const auto found = direct->FindBuffer(address, size)) {
            if (!write && !in_async) RytyVr::Early::Note(RytyVr::Early::g_dispatch ? RytyVr::Early::ByDispatch : RytyVr::Early::InPlace);
            if (!mirror) {
                Ctx().memo_kind = MemoKind::InPlace; // OPT-003 (vertices and indices keep looking:
            }                                  // they become mirrors when bound again)
            return std::pair{found->first->Handle(), found->second};
        }
    }
    if (!write) {
        if (const auto gathered = GatherOnGpu(address, size)) {
            return gathered;
        }
    }
    if (write) {
        if (Region* region = MakeRegion(address, size, true)) {
            // FIX-GT7-122: a region in GT7's per-frame memory, where ranges should stay in guest
            // memory (the next work drops it; other listed ranges get such regions at loads).
            if (const VAddr pf = PerFrameListed().first;
                pf != 0 && address < PerFrameEnd() && address + size > pf) {
                static std::atomic<u32> logged{};
                if (logged.fetch_add(1, std::memory_order_relaxed) < 8) {
                    LOG_WARNING(Render_Vulkan,
                                "FIX-GT7-122: written range {:#x}+{:#x} in GT7's per-frame memory "
                                "is not in one imported view: a region holds it",
                                address, size);
                }
            }
            NATIVE_DIAGNOSTIC(++stats.region_binds);
            return std::pair{vk::Buffer{Handle<VkBuffer_T>(region->buffer->NativeHandle())},
                             u64{address - region->begin}};
        }
        NATIVE_DIAGNOSTIC(++stats.unbound);
        static std::atomic<u32> logged{};
        if (Sample(logged)) {
            LOG_WARNING(Render_Vulkan,
                        "NAT-101: written range {:#x}+{:#x} is not in one imported view; bound "
                        "empty",
                        address, size);
        }
        return std::nullopt;
    }
    if (size > 64_MB) {
        NATIVE_DIAGNOSTIC(++stats.unbound);
        static std::atomic<u32> logged{};
        if (Sample(logged)) {
            LOG_WARNING(Render_Vulkan,
                        "NAT-101: read range {:#x}+{:#x} is not in one imported view and too "
                        "large to copy; bound empty",
                        address, size);
        }
        return std::nullopt;
    }
    g_inplace_diag_snapshot = true; // DIAG-GTS-524
    return SnapshotRange(address, size);
}

std::optional<std::pair<vk::Buffer, u64>> NativeRenderer::SnapshotRange(VAddr address, u64 size) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::SnapshotRange}; // DIAG-SGT-023
    // A snapshot of what the range holds now, in the list's upload memory (zeros where the CPU
    // can't read it: NAT-106).
    NATIVE_DIAGNOSTIC(++stats.copied_reads);
    NATIVE_DIAGNOSTIC(stats.copied_bytes += size);
    if (Ctx().stream.list && size > 4_KB && size <= SnapshotMemoMaxBytes) {
        if (!Ctx().snapshot_upload_memo) Ctx().snapshot_upload_memo = std::make_unique<SnapshotUploadMemo>();
        auto& cache = *Ctx().snapshot_upload_memo;
        const u64 lease_frame = frame + (frame != UINT64_MAX);
        static const bool direct_compare = [] {
            const char* value = std::getenv("SHADGT_NATIVE_SNAPSHOT_DIRECT_COMPARE");
            return !value || value[0] != '0';
        }();
        const u64 readable = Native::ReadablePrefix(reinterpret_cast<const void*>(address), size);
        const auto candidate = direct_compare && readable == size ? cache.hints.Candidate(address, size) : std::nullopt;
        const SnapshotLease::Range source{address, size};
        const auto source_pages = SnapshotLease::Pages(source);
        const auto& protocol = SnapshotLease::BackingProtocol::Get();
        std::unique_ptr<void, SnapshotLease::BackingProtocol::ReleasePinFn> source_pin{
            nullptr, protocol.release_pin};
        std::optional<Native::CpuStackRegistry::Lease> source_stack;
        std::optional<SnapshotLease::Id> capture_lease;
        SnapshotLease::Mapping capture_before{};
        bool new_lease = false, protected_source = false;
        bool capture_committed = false;
        SCOPE_EXIT {
            source_pin.reset();
            if (capture_lease && new_lease && !capture_committed) {
                // Failed/abandoned arming must not exhaust the bounded owner
                // table. Release only metadata here; reconcile OS watches with
                // every other live owner through the normal retirement path.
                try {
                    std::scoped_lock watch_lock{fill_watch_mutex};
                    if (const auto pages = cache.leases.Release(*capture_lease, false)) {
                        retired_watch_ranges.emplace_back(pages->address, pages->address + pages->size);
                    }
                } catch (...) {
                    // Fail closed even during exception unwinding. Existing
                    // page fault handling still owns any unreconciled watch.
                    SnapshotLease::MarkUnsafe(address, size);
                }
            }
        };
        const auto reject_mapping = [&] {
            // Our own re-protection can advance the epoch. Remember the state
            // after the failed attempt, rather than immediately missing this
            // negative cache on the following draw.
            const auto after = protocol.ReadMapping(false);
            if (after.idle && after.epoch)
                cache.failed[cache.failed_cursor++ % cache.failed.size()] = {address, size, after.epoch};
        };
        // First use already needs the original exact capture/upload. Arm only
        // once the current list has an address/size candidate to reuse, rather
        // than protecting one-off sources that may never be requested again.
        if (SnapshotLease::Requested() && protocol.Available() && source_pages &&
            readable == size && candidate) {
            source_stack.emplace(Native::CpuStacks());
            const bool stack_allowed = source_stack->Allowed(
                source_pages->address, source_pages->address + source_pages->size);
            if (stack_allowed && candidate) {
                const auto token = cache.tokens.Get(*candidate);
                const auto fast = cache.memo.WithSlot(0, *candidate, size, [&](std::span<const u8>) {
                    return cache.leases.ReuseChecked(token, cache.tokens.Epoch(), source, true,
                        [&] { return protocol.ReadMapping(true); }, lease_frame);
                });
                if (fast) {
                    LEASE_COUNT(++cache.lease_hits);
                    LEASE_COUNT(cache.lease_bytes += size);
                    NATIVE_DIAGNOSTIC(++stats.snapshot_memo_hits);
                    NATIVE_DIAGNOSTIC(stats.snapshot_upload_bytes_saved += size);
                    return *fast;
                }
            }
            if (!stack_allowed) {
                LEASE_COUNT(++cache.lease_stack_rejected);
            } else if (!cache.poison.Safe(*source_pages)) {
                LEASE_COUNT(++cache.lease_poisoned);
#ifndef NDEBUG
                if (SnapshotLease::PoisonTraceRequested()) {
                    const u32 causes = protocol.causes ? protocol.causes(address, size) : 0;
                    for (unsigned bit = 0; bit < cache.poison_cause_calls.size(); ++bit) {
                        const bool selected = bit == 8 ? causes == 0 : (causes & (1u << bit)) != 0;
                        if (selected) {
                            ++cache.poison_cause_calls[bit];
                            cache.poison_cause_bytes[bit] += size;
                        }
                    }
                }
#endif
            } else if (!cache.leases.FindOwned(source, lease_frame) && !cache.leases.HasCapacityFor(source)) {
                // This rejects only an optimization. Do not query, pin or
                // change page protection for a range we cannot own; the exact
                // comparison/copy path below remains authoritative.
                LEASE_COUNT(++cache.lease_capacity_rejected);
            } else {
                const auto state = protocol.ReadMapping(false);
                const bool failed_before = std::ranges::any_of(cache.failed, [&](const auto& item) {
                    return item.epoch && item.epoch == state.epoch &&
                           item.address == address && item.size == size;
                });
                if (state.idle && !failed_before) {
                    SnapshotLease::Mapping eligible{};
                    bool known_backing = false;
                    if (const auto known = cache.leases.KnownBacking(source, state)) {
                        eligible = *known;
                        known_backing = true;
                        LEASE_COUNT(++cache.lease_backing_reused);
                    } else {
                        eligible = protocol.Query(source);
                        LEASE_COUNT(++cache.lease_backing_queries);
                    }
                    source_pin.reset(SnapshotLease::Good(eligible) ?
                        protocol.pin(source_pages->address, source_pages->size) : nullptr);
                    if (source_pin) {
                        // Synchronize owner insertion and page protection with watch
                        // retirement. Metadata locks never span OS calls or copying.
                        std::scoped_lock watch_lock{fill_watch_mutex};
                        // Reserve before registering a new owner, so abandonment
                        // cannot allocate from the scope-exit path.
                        retired_watch_ranges.reserve(retired_watch_ranges.size() + 1);
                        const auto previous_owner = cache.leases.FindOwned(source, lease_frame);
                        bool touched_watch = false;
                        // Verify receipt still matches under the acquired pin. If protection
                        // changed between KnownBacking and pin acquisition, the epoch advanced
                        // and we must fall back to ProtectAndVerify to check read-only state.
                        bool receipt_matches = false;
                        if (known_backing) {
                            const auto current = protocol.ReadMapping(false);
                            const auto receipt = SnapshotLease::ReuseBackingReceipt(
                                source, source, eligible, current, cache.poison.Safe(*source_pages));
                            if (receipt) {
                                capture_before = *receipt;
                                receipt_matches = true;
                                LEASE_COUNT(++cache.lease_backing_reused);
                            }
                        }
                        if (receipt_matches) {
                            // Fast path: backing unchanged, receipt valid under pin.
                            protected_source = true;
                        } else {
                            // Slow path: either no KnownBacking, or receipt invalidated by
                            // protection change. Run full ProtectAndVerify to verify current state.
                            try {
#ifdef _WIN32
                                const DWORD previous_error = GetLastError();
                                protected_source = SnapshotLease::ProtectAndVerify(
                                    source_pages->address, source_pages->size,
                                    [](u64 at, SnapshotLease::ReceiptRegion& region) {
                                        MEMORY_BASIC_INFORMATION mbi{};
                                        if (!VirtualQuery(reinterpret_cast<const void*>(at), &mbi, sizeof(mbi)))
                                            return false;
                                        region.begin = reinterpret_cast<u64>(mbi.BaseAddress);
                                        region.size = mbi.RegionSize;
                                        region.committed_mapped = mbi.State == MEM_COMMIT &&
                                            mbi.Type == MEM_MAPPED && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS));
                                        const auto access = mbi.Protect & 0xff;
                                        region.access = access == PAGE_READONLY ? SnapshotLease::ReceiptAccess::ReadOnly :
                                            access == PAGE_READWRITE ? SnapshotLease::ReceiptAccess::ReadWrite :
                                            SnapshotLease::ReceiptAccess::Other;
                                        return true;
                                    },
                                    [&](u64 begin, u64 bytes) {
                                        u64 covered = 0; bool non_exec = true;
                                        r.memory->ForEachExecRange(begin, bytes, [&](VAddr at, u64 count, bool exec) {
                                            if (exec || covered > bytes || count > bytes - covered ||
                                                at != begin + covered) non_exec = false;
                                            if (count <= bytes - std::min(covered, bytes)) covered += count;
                                        });
                                        return non_exec && covered == bytes;
                                    },
                                    [](u64, u64) {
                                        // All P1/P2 import entry points are disabled by these
                                        // immutable startup modes. A later DLL load revokes leases.
#ifndef NDEBUG
                                        if (VideoCore::g_imported_count.load(std::memory_order_acquire) != 0)
                                            return false;
#endif
                                        return SnapshotLease::PrototypeCompatible();
                                    },
                                    [&](u64 begin, u64 bytes) {
                                        touched_watch = true;
                                        WatchPages(begin, bytes);
                                        return true;
                                    },
                                    [&](u64 begin, u64 bytes) {
                                        r.page_manager.ReapplyProtection(begin, bytes);
                                        return true;
                                    });
                                SetLastError(previous_error);
#endif
                            } catch (...) {
                                protected_source = false;
                            }
                            // Re-protection changes the epoch itself. Establish the
                            // capture checkpoint afterward, while the pin still
                            // excludes guest remap and semantic permission changes.
                            if (protected_source) {
                                const auto current = protocol.ReadMapping(false);
                                const auto receipt = SnapshotLease::ReuseBackingReceipt(
                                    source, source, eligible, current, cache.poison.Safe(*source_pages));
                                if (receipt) {
                                    capture_before = *receipt;
                                    LEASE_COUNT(++cache.lease_backing_reused);
                                } else {
                                    capture_before = protocol.Query(source);
                                    LEASE_COUNT(++cache.lease_backing_queries);
                                }
                            }
                        }
                        if (SnapshotLease::Good(capture_before)) {
                            if (previous_owner) capture_lease = previous_owner->id;
                            else {
                                capture_lease = cache.leases.Begin(source, capture_before, lease_frame);
                                new_lease = capture_lease.has_value();
                            }
                        }
                        if (!capture_lease) {
                            if (previous_owner) cache.leases.Invalidate(previous_owner->id);
                            else if (touched_watch)
                                retired_watch_ranges.emplace_back(source_pages->address,
                                    source_pages->address + source_pages->size);
                            source_pin.reset();
                            reject_mapping();
                            LEASE_COUNT(++cache.lease_protection_rejected);
                        }
                    } else {
                        reject_mapping();
                        LEASE_COUNT(++cache.lease_mapping_rejected);
                    }
                }
            }
        } else if (SnapshotLease::Requested()) {
            LEASE_COUNT(if (!candidate) ++cache.lease_first_use_deferred;
                              else ++cache.lease_unavailable);
        }
        // This callback runs only after an exact comparison/capture established
        // the current memo bytes. The upload binding remains owned by this list.
        bool capture_finished = false;
        std::optional<SnapshotLease::Id> certified_lease;
        SnapshotLease::Mapping capture_after{};
        const auto finish_capture = [&](bool exact) {
            if (capture_finished) return;
            capture_finished = true;
            if (!capture_lease || !protected_source || !exact) {
                if (capture_lease) cache.leases.Invalidate(*capture_lease);
                source_pin.reset();
                return;
            }
            const auto after = protocol.ReadMapping(true);
            capture_after = after;
            if (new_lease) {
                if (cache.leases.Commit(*capture_lease, capture_before, after, true, true))
                    certified_lease = capture_lease;
            } else {
                certified_lease = cache.leases.Renew(*capture_lease, capture_before, after, true, true);
            }
            capture_committed = certified_lease.has_value();
            source_pin.reset(); // Never retain a registry pin across Allocate/Splice/GPU waits.
            if (!certified_lease) {
                LEASE_COUNT(++cache.lease_rejected);
                return;
            }
            LEASE_COUNT(++cache.lease_armed);
        };
        const auto certify = [&](size_t slot, bool exact) {
            cache.tokens.Forget(static_cast<unsigned>(slot));
            finish_capture(exact);
            if (!certified_lease) return;
            const auto now = protocol.ReadMapping(true);
            cache.tokens.Set(static_cast<unsigned>(slot),
                cache.leases.Bind(*certified_lease, cache.tokens.Epoch(), source, capture_after, now, true, true));
        };
        if (candidate) {
            const auto hit = cache.memo.WithSlot(0, *candidate, size, [&](std::span<const u8> previous) {
                NATIVE_DIAGNOSTIC(++stats.snapshot_direct_attempts);
                bool equal = false;
                const bool ok = Core::RytyMemory::GuardedEqual(
                    reinterpret_cast<const void*>(address), previous.data(), size, equal);
                NATIVE_DIAGNOSTIC(if (!ok) ++stats.snapshot_direct_faults);
                return ok && equal;
            });
            if (hit) {
                certify(*candidate, true);
                NATIVE_DIAGNOSTIC(++stats.snapshot_direct_hits);
                NATIVE_DIAGNOSTIC(stats.snapshot_direct_bytes += size);
                NATIVE_DIAGNOSTIC(++stats.snapshot_memo_hits);
                NATIVE_DIAGNOSTIC(stats.snapshot_upload_bytes_saved += size);
                return *hit;
            }
        }
        if (!cache.scratch) cache.scratch = std::make_unique_for_overwrite<u8[]>(SnapshotMemoMaxBytes);
        u8* const captured = cache.scratch.get();
        bool exact_capture = readable == size;
        if (readable != 0 && !Core::RytyMemory::GuardedCopy(
                                 captured, reinterpret_cast<const void*>(address), readable)) {
            exact_capture = false;
            finish_capture(false);
            r.memory->CopySparseMemory(address, captured, readable);
        }
        if (readable < size) std::memset(captured + readable, 0, size - readable);
        const std::span<const u8> bytes{captured, static_cast<size_t>(size)};
        const auto lookup = cache.memo.Find(0, bytes, [](const void* data, size_t length) {
            return Native::Parallel::AdaptiveXXH3(data, length);
        });
        if (lookup.binding) {
            cache.hints.Remember(lookup.slot, address, size);
            certify(lookup.slot, exact_capture);
            NATIVE_DIAGNOSTIC(++stats.snapshot_memo_hits);
            NATIVE_DIAGNOSTIC(stats.snapshot_upload_bytes_saved += size);
            return *lookup.binding;
        }
        NATIVE_DIAGNOSTIC(++stats.snapshot_memo_misses);
        finish_capture(exact_capture);
        const auto [buffer, offset, data] = Allocate(size, r.instance.StorageMinAlignment());
        std::memcpy(data, captured, size);
        const std::pair binding{buffer, offset};
        cache.hints.Forget(lookup.slot);
        cache.tokens.Forget(static_cast<unsigned>(lookup.slot));
        if (cache.memo.Store(lookup, 0, bytes, binding)) {
            cache.hints.Remember(lookup.slot, address, size);
            certify(lookup.slot, exact_capture);
        }
        return binding;
    }
    const auto [buffer, offset, data] = Allocate(size, r.instance.StorageMinAlignment());
    const u64 readable = Native::ReadablePrefix(reinterpret_cast<const void*>(address), size);
    // FIX-160: the game can release part of the range meanwhile (zeros there then).
    if (readable != 0 &&
        !Core::RytyMemory::GuardedCopy(data, reinterpret_cast<const void*>(address), readable)) {
        r.memory->CopySparseMemory(address, data, readable);
    }
    if (readable < size) {
        std::memset(data + readable, 0, size - readable);
    }
    return std::pair{buffer, offset};
}

std::optional<std::pair<vk::Buffer, u64>> NativeRenderer::GatherOnGpu(VAddr address, u64 size) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::GatherOnGpu}; // DIAG-SGT-023
    auto* direct = r.buffer_cache.GetDirectMemory();
    if (!direct || size > 256_MB || !direct->EnsureImported(address, size)) {
        return std::nullopt;
    }
    // PERF-GTS-365: every bind of a range that spans imported views made a new buffer and copy,
    // kept until the list retired. At the Nurburgring start one 3.6 MB range bound by many draws
    // filled 8 to 15 GB of video memory this way (6.7 GB budget): the driver paged, and frames
    // took 300 ms to 3.5 s. A list now gathers each range once.
    static const bool reuse_gathers = [] {
        const char* env = std::getenv("SHADGT_GATHER_REUSE");
        return !(env && env[0] == '0');
    }();
    // The open list's gathers; none when no list is open (they go with it), so a hit needs no
    // Begin(). The report reads the clock every 1024 calls, not on each one.
    static u64 reused = 0, made = 0, calls = 0; // recorder thread only
    static u64 made_bytes = 0, capped = 0;       // FIX-SGT-282
    static auto since = std::chrono::steady_clock::now();
    if ((++calls & 1023) == 0) {
        if (const auto now = std::chrono::steady_clock::now(); now - since >= std::chrono::seconds{10}) {
            LOG_INFO(Render_Vulkan,
                     "PERF-GTS-365 (10 s): GPU gathers {} reused, {} made ({} MB), {} over the "
                     "list limit (FIX-SGT-282)",
                     reused, made, made_bytes >> 20, capped);
            reused = made = made_bytes = capped = 0;
            since = now;
        }
    }
    // FIX-SGT-282: GT7's per-frame reads (~90-110 MB, one end, starts a few hundred bytes apart)
    // are gathered once the 32 span views are taken. Matching only the exact range, each start
    // made its own buffer: at a race's results 17 GB against a 7 GB budget, then the device was
    // lost (RTX 4070 Laptop). A gather holding the range is used at an offset, a new one of 16 MB
    // or more takes in the gathers it overlaps and starts at a MiB, and a list holds at most
    // SHADGT_GATHER_LIST_MB of them (512; 0: no limit).
    static const u64 list_cap = [] {
        const char* env = std::getenv("SHADGT_GATHER_LIST_MB");
        return (env && *env ? std::strtoull(env, nullptr, 10) : 512ull) << 20;
    }();
    const VAddr want_end = address + size;
    VAddr lo = address, hi = want_end;
    if (reuse_gathers && !Ctx().stream.gathers.empty()) {
        auto& gathers = Ctx().stream.gathers;
        if (const u64 unmaps = g_guest_unmaps.load(std::memory_order_acquire); unmaps != Ctx().stream.gather_unmaps) {
            gathers.clear();
            Ctx().stream.gather_max = 0;
            Ctx().stream.gather_unmaps = unmaps;
        } else if (const auto found = gathers.find({address, size}); found != gathers.end()) {
            ++reused;
            return std::pair{found->second, u64{0}};
        } else {
            // A gather [b, b + n) holding the range starts at or after want_end - gather_max.
            const u64 max = Ctx().stream.gather_max;
            const VAddr from = want_end > max ? want_end - max : 0;
            for (auto it = gathers.lower_bound({from, 0}); it != gathers.end() && it->first.first <= address; ++it) {
                if (it->first.first + it->first.second >= want_end) {
                    ++reused;
                    return std::pair{it->second, u64{address - it->first.first}};
                }
            }
            // The gathers this one overlaps or touches: the new one covers them too.
            for (auto it = gathers.lower_bound({address > max ? address - max : 0, 0});
                 it != gathers.end() && it->first.first <= want_end; ++it) {
                if (it->first.first + it->first.second >= address) {
                    lo = std::min<VAddr>(lo, it->first.first);
                    hi = std::max<VAddr>(hi, it->first.first + it->first.second);
                }
            }
        }
    }
    // Only large reads are widened: small ones (most gathers) copy just their bytes, as before.
    constexpr u64 WidenFrom = 16_MB;
    if (reuse_gathers && size >= WidenFrom) {
        const VAddr rounded = lo & ~VAddr{1_MB - 1};
        if (hi - rounded <= 256_MB && direct->EnsureImported(rounded, hi - rounded)) {
            lo = rounded;
        } else if ((lo != address || hi != want_end) &&
                   (hi - lo > 256_MB || !direct->EnsureImported(lo, hi - lo))) {
            lo = address; // the exact range was imported above
            hi = want_end;
        }
    } else {
        lo = address;
        hi = want_end;
    }
    const u64 gather_size = hi - lo;
    if (list_cap != 0 && Ctx().stream.gather_bytes + gather_size > list_cap) {
        ++capped;
        static std::atomic<u32> logged{};
        if (Sample(logged)) {
            LOG_WARNING(Render_Vulkan,
                        "FIX-SGT-282: read {:#x}+{:#x} not gathered: this list's gathers hold {} "
                        "MB (SHADGT_GATHER_LIST_MB={})",
                        address, size, Ctx().stream.gather_bytes >> 20, list_cap >> 20);
        }
        return std::nullopt;
    }
    ++made;
    made_bytes += gather_size;
    if (!in_async) RytyVr::Early::Note(RytyVr::Early::Gather); // PERF-GT7-769
    auto gathered = device->CreateBuffer({.size = gather_size,
                                          .usage = Native::Rhi::BufferUsageStorage |
                                                   Native::Rhi::BufferUsageVertex |
                                                   Native::Rhi::BufferUsageIndex |
                                                   Native::Rhi::BufferUsageIndirect |
                                                   Native::Rhi::BufferUsageTransferDst,
                                          .memory = Native::Rhi::MemoryKind::DeviceLocal,
                                          .name = "native gather"});
    if (!gathered) {
        return std::nullopt;
    }
    AfterSide(lo, hi, SecondQueue::Gather); // PERF-SGT-496
    Stream& s = Begin();
    // Copies run outside rendering, after what earlier work wrote; the draw waits for them
    // (the next barrier: they count as written buffers).
    GlobalBarrier();
    const vk::Buffer dst{Handle<VkBuffer_T>(gathered->NativeHandle())};
    const bool all = direct->ForEachPart(
        lo, gather_size, [&](const VideoCore::Buffer& view, u64 view_offset, u64 offset, u64 bytes) {
            s.cmd.copyBuffer(view.Handle(), dst,
                             vk::BufferCopy{.srcOffset = view_offset, .dstOffset = offset,
                                            .size = bytes});
        });
    s.buffers_written = true;
    s.keep.push_back(std::move(gathered));
    s.gather_bytes += gather_size; // FIX-SGT-282: held until the list retires
    if (!all) {
        return std::nullopt;
    }
    if (reuse_gathers) { // PERF-GTS-365
        if (s.gathers.empty()) s.gather_unmaps = g_guest_unmaps.load(std::memory_order_acquire);
        // FIX-SGT-282: the gathers this one holds are not looked at again (newer bytes here).
        std::erase_if(s.gathers, [&](const auto& entry) {
            return entry.first.first >= lo && entry.first.first + entry.first.second <= hi;
        });
        s.gathers.emplace(std::pair{lo, gather_size}, dst);
        s.gather_max = std::max(s.gather_max, gather_size);
    }
    NATIVE_DIAGNOSTIC(++stats.gathers);
    NATIVE_DIAGNOSTIC(stats.gathered_bytes += gather_size);
    return std::pair{dst, u64{address - lo}};
}

} // namespace Vulkan
