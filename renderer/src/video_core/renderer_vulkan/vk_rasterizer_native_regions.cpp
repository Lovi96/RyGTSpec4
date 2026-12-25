// REFACTOR-SGT-308: NativeRenderer's regions, mirrors and region writebacks, moved from vk_rasterizer_native.cpp.
#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"
#include "ryty_gpu/ryty_vr.h"
#include "video_core/renderer_vulkan/card_writes.h"
#include "video_core/renderer_vulkan/cull_watch.h" // DIAG-GT7-457

namespace Vulkan {


// PERF-SGT-046: RegionOver searched the region tree, about 8 scattered nodes deep with GT7's ~230
// regions, and a buffer binding asks it up to four times: 3-4% of GT7's recorder in Pro mode
// (Tokyo, nsys, 20-11). It now searches flat sorted copies of the regions' bounds, a few KB that
// stay in cache, rebuilt after each change of the map (0-18 a 10 s in a race).
void NativeRenderer::RebuildRegionIndex() {
    region_begins.clear();
    region_ends.clear();
    region_ptrs.clear();
    region_begins.reserve(regions.size());
    region_ends.reserve(regions.size());
    region_ptrs.reserve(regions.size());
    for (auto& [begin, region] : regions) {
        region_begins.push_back(region.begin);
        region_ends.push_back(region.end);
        region_ptrs.push_back(&region);
    }
    region_first.resize((size_t{1} << (40 - RegionGranuleBits)) + 1);
    size_t before = 0;
    for (size_t granule = 0; granule < region_first.size(); ++granule) {
        while (before < region_begins.size() && region_begins[before] < (u64(granule) << RegionGranuleBits)) ++before;
        region_first[granule] = u32(before);
    }
}

NativeRenderer::Region* NativeRenderer::RegionOver(VAddr address, u64 size) {
    size_t from = 0, to = region_begins.size();
    if (const u64 granule = address >> RegionGranuleBits; granule + 1 < region_first.size()) {
        from = region_first[granule];
        to = region_first[granule + 1];
    }
    const size_t i = size_t(std::upper_bound(region_begins.begin() + from, region_begins.begin() + to, address) -
                            region_begins.begin());
    if (i != 0 && address < region_ends[i - 1]) {
        return region_ptrs[i - 1];
    }
    if (i != region_begins.size() && region_begins[i] < address + size) {
        return region_ptrs[i];
    }
    return nullptr;
}

namespace {
/// What RefreshRegion works with for a page.
struct RefreshPagePlan {
    std::vector<VideoCore::DirectMemory::LeasedPart> whole;
    std::vector<std::pair<VAddr, VAddr>> downloads;
    std::vector<std::vector<VideoCore::DirectMemory::LeasedPart>> download_parts;
    std::unique_ptr<std::array<u8, 4096>> before; ///< from before the CPU's first write
    vk::Buffer upload{};
    u64 upload_offset{};
    u8* mapped{};
    u64* cpu_frame{}; ///< the page's entry in the region's cpu_pages
    bool remapped{};
    bool listed{}; ///< in downloaded_ranges
    bool opened_ahead{};
    bool download_only{};
    bool cpu_whole{}; // FIX-SGT-254: no imports; the page comes whole from the CPU copy

    void Clear() { // (the lists' storage stays)
        whole.clear();
        downloads.clear();
        download_parts.clear();
        before.reset();
        upload = nullptr;
        upload_offset = 0;
        mapped = nullptr;
        cpu_frame = nullptr;
        remapped = listed = opened_ahead = download_only = cpu_whole = false;
    }
};
struct RefreshScratch {
    std::vector<VAddr> pages;
    std::vector<RefreshPagePlan> plans; ///< at least as many
    std::vector<size_t> download_pages;

    void Clear() {
        const size_t used = std::min(pages.size(), plans.size());
        for (size_t i = 0; i < used; ++i) plans[i].Clear(); // (leases and page copies go now)
        if (plans.size() > 1024) std::vector<RefreshPagePlan>{}.swap(plans); // (a large one gives it back)
        pages.clear();
        download_pages.clear();
    }
};
} // namespace

namespace {
// PERF-GTS-369: room a growing region gets past the asked end; SHADGT_REGION_GROW_MB (default 64,
// 0 = off, the old exact size).
u64 RegionGrowSlack() {
    static const u64 slack = [] {
        const char* env = std::getenv("SHADGT_REGION_GROW_MB");
        return u64(env && *env ? std::strtoull(env, nullptr, 10) : 64) * 1_MB;
    }();
    return slack;
}
// PERF-GT7-805: room before the asked begin; SHADGT_REGION_GROW_FRONT_MB (default 8, 0: none, as before).
u64 RegionFrontSlack() {
    static const u64 slack = [] {
        const char* env = std::getenv("SHADGT_REGION_GROW_FRONT_MB");
        return u64(env && *env ? std::strtoull(env, nullptr, 10) : 8) * 1_MB;
    }();
    return slack;
}
// FIX-GT7-794 (SHADGT_REGION_MAKE_SAFE=0: as before): while an area is made again, its old ones are out of the map and it is not in yet. A write
// of the CPU then kept no copy of the page, one waiting to be sorted went nowhere, and a picture on its way back missed the area.
bool RegionMakeSafe() {
    static const bool safe = [] {
        const char* env = std::getenv("SHADGT_REGION_MAKE_SAFE");
        return !(env && env[0] == '0');
    }();
    return safe;
}
} // namespace

NativeRenderer::Region* NativeRenderer::MakeRegion(VAddr address, u64 size, bool write) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::MakeRegion}; // DIAG-SGT-023
    if (RegionMakeSafe()) { // what is on its way still finds the old areas
        Begin();
        if (!in_async && !writebacks.empty()) {
            region_make_pictures += u32(writebacks.size());
            GlobalBarrier();
        }
        SortRegionWrites();
    }
    CloseHeldWritebacks(); // before the regions change: a plan names them
    auto* direct = r.buffer_cache.GetDirectMemory();
    // The new region takes in every region it overlaps (their GPU-written contents kept).
    VAddr begin = Common::AlignDown(address, 4096);
    VAddr end = Common::AlignUp(address + size, 4096);
    std::vector<Region> merged;
    static_assert(std::is_nothrow_move_constructible_v<Region>);
    Region region;
    size_t region_count;
    {
        std::shared_lock map_lock{buffer_map_mutex};
        region_count = regions.size();
    }
    merged.reserve(region_count);
    retired_watch_ranges.reserve(retired_watch_ranges.size() + region_count);
    // FIX-SGT-012 (SHADGT_REGION_AVOID_LISTED=0: as before): a region never grows or merges into a
    // listed in-place range the asked range does not reach and no region there holds already.
    // FIX-SGT-004 sends binds in those ranges to guest memory, but a region could still cover
    // them: in GT7's rain one grew to 0x101d8d9000-0x102ee1e000 (277 MB, 666 textures) over the
    // GPU culling block 0x1020000000-0x1020412000. Its watched pages faulted on the compute
    // queue's read pointer GT7 keeps there (0x1020000440, 0x10202355c0), and reads through the
    // region met bytes the culling passes wrote in place: the road went dark for single frames,
    // also while paused (shown by SHADGT_NATIVE_WRITE_REGIONS=0 and a Shift+F8 dump).
    static const bool avoid_listed = [] {
        const char* env = std::getenv("SHADGT_REGION_AVOID_LISTED");
        return !(env && env[0] == '0');
    }();
    const auto takes_listed = [&](VAddr from, VAddr to) {
        if (!avoid_listed) return false;
        for (const auto& [listed_begin, listed_end] : NativeInplaceRanges()) {
            if (from >= listed_end || to <= listed_begin) continue;
            if (address < listed_end && address + size > listed_begin) continue; // asked for
            bool held = false;
            for (const auto& [base, other] : regions) {
                if (other.begin < listed_end && other.end > listed_begin && other.begin < to &&
                    other.end > from) {
                    held = true;
                    break;
                }
            }
            if (!held) return true;
        }
        return false;
    };
    {
        std::unique_lock map_lock{buffer_map_mutex}; // OPT-010
        const auto action = Native::ReplaceOverlappingRegions(
            regions, begin, end, write, size, 1_GB,
            [&](VAddr from, VAddr to) {
                return direct && to - from <= 1_GB && r.IsMappedStart(from) &&
                       r.memory->IsValidGpuMapping(from, to - from) &&
                       !takes_listed(from, to); // FIX-SGT-012
            }, [&](VAddr from, VAddr to) {
            region.begin = from;
            region.end = to;
            if (RegionMakeSafe()) region_being_made = {from, to}; // FIX-GT7-794: the lock is still held
            // NativeRenderer::mutex serializes region map writers; only hold the
            // map lock for planning and the non-throwing removal pass.
            map_lock.unlock();
            region.buffer = device->CreateBuffer({.size = to - from,
                .usage = Native::Rhi::BufferUsageStorage | Native::Rhi::BufferUsageVertex |
                         Native::Rhi::BufferUsageIndex | Native::Rhi::BufferUsageIndirect |
                         Native::Rhi::BufferUsageTransferSrc | Native::Rhi::BufferUsageTransferDst,
                .memory = Native::Rhi::MemoryKind::DeviceLocal, .name = "native region"});
            map_lock.lock();
            return bool(region.buffer);
        }, [&](Region&& old) {
                retired_watch_ranges.emplace_back(old.begin, old.end);
                merged.push_back(std::move(old));
                ++regions_taken_in;
        }, RegionGrowSlack(), RegionFrontSlack());
        NoteOwnedMapChange(); // PERF-GT7-133: regions may have been taken out
        RebuildRegionIndex(); // PERF-SGT-046
        if (action == Native::RegionMergeDisposition::Preserve) {
            region_being_made = {};
            return nullptr;
        }
    }
    AfterSide(begin, end, SecondQueue::Replace); // PERF-SGT-496: what a list there still writes is copied over as well
    StampBuffers(begin, end); // FEAT-SGT-084
    Native::MemoCountNow(Native::MemoMoveRegion);
    ++buffer_generation; // OPT-003: regions are taken in or made
    buffer_log.Note(begin, end); // OPT-010
#ifdef RYGT_VR_DEV
    if (end - begin >= 64_MB) { // DIAG-GT7-805
        std::string from;
        for (const auto& old : merged) if (from.size() < 300) from += fmt::format(" {:x}-{:x}", old.begin, old.end);
        std::fprintf(stderr, "[grown] %llx-%llx for %llx+%llx %s by %llx, from %zu:%s\n", static_cast<unsigned long long>(begin), static_cast<unsigned long long>(end), static_cast<unsigned long long>(address),
                     static_cast<unsigned long long>(size), write ? "written" : "read", static_cast<unsigned long long>(g_bind_hash), merged.size(), from.c_str());
    }
#endif
    // DIAG-SGT-013: a region that covers part of a listed in-place range, and what asked for it.
    static std::atomic<u32> listed_regions_logged{0};
    if (listed_regions_logged.load(std::memory_order_relaxed) < 24 &&
        std::ranges::any_of(NativeInplaceRanges(), [&](const auto& range) {
            return begin < range.second && end > range.first;
        }) && listed_regions_logged.fetch_add(1, std::memory_order_relaxed) < 24) {
        LOG_WARNING(Render_Vulkan,
                    "DIAG-SGT-013: region {:#x}-{:#x} over a listed in-place range; asked {:#x}+{:#x} "
                    "({}), {} regions taken in, frame {}",
                    begin, end, address, size, write ? "write" : "read", merged.size(), frame);
    }
    // GPU-only guest allocations need not have CPU-importable backing. They still need
    // storage for shader writes (including the terrain's persistent shadow map).
    // PERF-GT7-131 (SHADGT_REGION_COPY=0 off): a region over small mappings not imported yet (a
    // streamed texture's memory that a shader also writes) takes its first bytes from a copy,
    // as one over memory that cannot be imported does: these were two thirds of the imports
    // left in a driven race after PERF-GT7-130 (~0.2 ms each, hundreds in one frame).
    static const bool region_copy = [] {
        const char* env = std::getenv("SHADGT_REGION_COPY");
        return !(env && env[0] == '0');
    }();
    RytyVr::Events::Note(in_async ? "region made by compute" : "region made", begin, end - begin);
    if (!merged.empty()) RytyVr::Events::Note(in_async ? "  by compute, with others taken in" : "  with others taken in", begin, merged.size());
    std::vector<Native::RegionInitRange> covered;
    covered.reserve(merged.size());
    for (const auto& old : merged) covered.push_back({old.begin,old.end});
    const auto gaps = Native::RegionInitGaps(begin,end,covered);
    u64 guest_init_bytes = 0;
    for (const auto gap : gaps) guest_init_bytes += gap.end-gap.begin;
    Stream& s = Begin();
    NoteRegionCopy(begin, end); // FEAT-GT7-300
    GlobalBarrier();
    const vk::Buffer dst{Handle<VkBuffer_T>(region.buffer->NativeHandle())};
    // Initialize only uncovered guest spans. The covered bytes come from the
    // authoritative old GPU buffers below, including their pending CPU dirty pages.
    for (const auto gap : gaps) {
        const u64 gap_size = gap.end-gap.begin;
        bool imported = !(region_copy && gap_size <= 64_MB &&
                          InSmallUnimportedMapping(*direct, gap.begin, gap_size)) &&
                        direct->EnsureImported(gap.begin,gap_size); // PERF-GT7-131
        if (imported) {
            imported = direct->ForEachPart(gap.begin,gap_size,
                [&](const VideoCore::Buffer& view,u64 view_offset,u64 offset,u64 bytes) {
                    s.cmd.copyBuffer(view.Handle(),dst,vk::BufferCopy{
                        .srcOffset=view_offset,.dstOffset=gap.begin-begin+offset,.size=bytes});
                });
        }
        if (!imported) {
            if (RegionMakeSafe()) WatchPages(gap.begin, gap_size); // before the CPU reads it: a write from now on is noted
            // A mapping can disappear after EnsureImported. Order any partial copies
            // before the complete sparse fallback for this gap.
            s.list->Barrier(Native::Rhi::ScopeTransfer,Native::Rhi::ScopeTransfer);
            for (u64 offset=0;offset<gap_size;) {
                const u64 bytes=NativeRegionUploadStep(gap_size-offset, ChunkSize());
                const auto [upload,upload_offset,data]=Allocate(bytes,4);
                r.memory->CopySparseMemory(gap.begin+offset,data,bytes);
                s.cmd.copyBuffer(upload,dst,vk::BufferCopy{
                    .srcOffset=upload_offset,.dstOffset=gap.begin-begin+offset,.size=bytes});
                offset+=bytes;
            }
        }
    }
    // Retain the existing transfer dependency before restoring authoritative data.
    // Planned guest gaps and old GPU ranges are disjoint.
    if (!merged.empty()) {
        s.list->Barrier(Native::Rhi::ScopeTransfer, Native::Rhi::ScopeTransfer);
    }
    for (auto& old : merged) {
        s.cmd.copyBuffer(vk::Buffer{Handle<VkBuffer_T>(old.buffer->NativeHandle())}, dst,
                         vk::BufferCopy{.srcOffset = 0,
                                        .dstOffset = old.begin - begin,
                                        .size = old.end - old.begin});
        s.keep.push_back(std::move(old.buffer)); // freed once the list ran
        // FIX-173: CPU writes to it not copied in yet are copied in at the new one's next use.
        region.dirty_pages.insert(region.dirty_pages.end(), old.dirty_pages.begin(),
                                  old.dirty_pages.end());
        for (const auto& [from, to] : old.held_downloads) { // PERF-GT7-720
            Native::AddPageDownloadRange(region.held_downloads, from, to);
        }
        region.cpu_pages->merge(*old.cpu_pages);
        region.gpu_pages->merge(*old.gpu_pages);
        region.dirty_sorted = false;
    }
    s.buffers_written = true;
    // CPU writes to it from now on are copied in before its next use.
    WatchPages(begin, end - begin);
    DropMirrors(begin, end - begin); // NAT-150: reads there use the region from now on
    NATIVE_DIAGNOSTIC(++stats.regions_made);
#if !defined(NDEBUG)
    if (end-begin >= 4_MB && !merged.empty()) {
        LOG_INFO(Render_Vulkan,
            "NAT-REGION-INIT: begin={:#x} bytes={} guest-init={} gpu-retained={} gaps={} old-regions={}",
            begin,end-begin,guest_init_bytes,end-begin-guest_init_bytes,gaps.size(),merged.size());
    }
    LOG_INFO(Render_Vulkan, "NAT-114: region {:#x}+{:#x} on the GPU ({} taken in)", begin,
             end - begin, merged.size());
#endif
    NoteHistory(begin, end - begin, 10, merged.size()); // DIAG-187 (diagnosis)
    std::unique_lock map_lock{buffer_map_mutex}; // OPT-010
    NoteOwnedMapChange(); // PERF-GT7-133
    auto [it, inserted] = regions.emplace(begin, std::move(region));
    RebuildRegionIndex(); // PERF-SGT-046
    region_being_made = {};
#ifdef RYGT_VR_DEV
    if (static u32 made = 0; ++made % 500 == 0) {
        std::fprintf(stderr, "[regions] %u made: %u pages kept meanwhile, %u pictures taken back before, %llu pages without a copy of before\n", made,
                     region_make_snapshots.load(), region_make_pictures, static_cast<unsigned long long>(CardWrites::g_unknown));
    }
#endif
    // FIX-GT7-892: what the CPU wrote while it was made goes in before its first use, as where a region grows (the second use came too
    // late: the first job may have written its result by then). Without the map's lock: this may fault and look into the map.
    map_lock.unlock();
    Region& made = it->second;
    if (RegionMakeSafe()) RefreshRegionAfterSide(made, address, size);
    return &made;
}

/// PERF-GT7-880 (SHADGT_MIRROR_NARROW=0: off): in one start of GT7 out of about five, the heap with the race's moving state (cars, cameras)
/// lay in the same 4 MB as something the card reads. The mirror made there was widened over it (PERF-GTS-388) and stayed although the game
/// writes it every frame (PERF-GT7-193): some 4,000 write faults a second and 200 pages a frame copied in for nobody. SUGO ran at 78
/// instead of 84 pictures/s, and the race's tick took 40 us instead of 2 between the switch of the cars and that of the camera, so that the
/// display's panels in the car jumped (FIX-GT7-874). A mirror in which the game writes six granules or more anew for 60 frames in a row
/// that nobody has asked for (16 there; 3 to 5 in usual starts, which stay as they are) goes; what was asked for is made anew without them,
/// and nothing is widened over those granules any more.
bool NativeRenderer::NarrowMirrors() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_MIRROR_NARROW");
        return env && *env ? env[0] != '0' : Common::VrAsked(); // (PERF-SGT-502, see DropMirrorsCardWrites)
    }();
    return on;
}

bool NativeRenderer::NarrowOver(VAddr begin, VAddr end) const {
    if (narrow_granules.empty() || begin >= end) return false;
    for (u64 granule = begin >> 16; granule <= (end - 1) >> 16; ++granule) {
        if (narrow_granules.contains(granule)) return true;
    }
    return false;
}

/// The end of a range with its slack (FIX-180), which does not reach into such granules.
VAddr NativeRenderer::CutSlack(VAddr end, VAddr with_slack) const {
    if (narrow_granules.empty()) return with_slack;
    for (VAddr at = end; at < with_slack; at = ((at >> 16) + 1) << 16) {
        if (narrow_granules.contains(at >> 16)) return at;
    }
    return with_slack;
}

/// The CPU wrote [from, to) of the mirror, `again`: also a few frames ago. True: the mirror has to go, its ranges are pending.
bool NativeRenderer::NarrowMirror(Mirror& mirror, VAddr from, VAddr to, bool again) {
    if (!again || !NarrowMirrors() || !mirror.asked) return false;
    for (VAddr page = from; page < to; page += 4096) {
        if (mirror.Asked(page)) return false;
    }
    constexpr u32 Many = 6;
    if (mirror.extra_seen != frame) mirror.extra_seen = frame, mirror.extra_granules = 0;
    const u32 before = mirror.extra_granules;
    mirror.extra_granules += u32(((to - 1) >> 16) - (from >> 16) + 1);
    if (before < Many && mirror.extra_granules >= Many) {
        mirror.extra_writes = frame - mirror.extra_frame > 8 ? 1 : mirror.extra_writes + 1;
        mirror.extra_frame = frame;
    }
    if (frame - mirror.extra_frame > 8) return false;
    if (mirror.extra_writes >= 30) { // the granules written from now on until it goes
        if (narrow_granules.size() > 100'000) narrow_granules.clear();
        for (u64 granule = from >> 16; granule <= (to - 1) >> 16; ++granule) narrow_granules[granule] = frame;
    }
    if (mirror.extra_writes < 60) return false;
    // The writes marked granules as the CPU's (IsDynamic), so that no mirror would be made there for minutes. NarrowOver and CutSlack keep the
    // heap out; the rest may be asked for again, now or later.
    for (u64 granule = mirror.begin >> 16; granule <= (mirror.end - 1) >> 16; ++granule) dynamic_granules.erase(granule), dynamic_strikes.erase(granule);
    size_t ranges = 0;
    u64 bytes = 0;
    for (VAddr page = mirror.begin; page < mirror.end;) {
        if (!mirror.Asked(page)) {
            page += 4096;
            continue;
        }
        const VAddr begin = page;
        while (page < mirror.end && mirror.Asked(page)) page += 4096;
        const VAddr end = CutSlack(page, std::min<VAddr>(page + 256_KB, mirror.end));
        pending_mirrors.emplace_back(begin, end);
        ++ranges, bytes += end - begin;
    }
#ifdef RYGT_VR_DEV
    std::string hot;
    for (u64 granule = mirror.begin >> 16; granule < mirror.end >> 16; ++granule) {
        if (narrow_granules.contains(granule)) hot += fmt::format(" {:x}", granule << 16);
    }
    std::fprintf(stderr, "[narrow] frame %llu: mirror %llx to %llx goes, %zu ranges in it are asked for, %llu KB with slack; written by the game:%s\n",
                 (unsigned long long)frame, (unsigned long long)mirror.begin, (unsigned long long)mirror.end, ranges, (unsigned long long)(bytes >> 10), hot.c_str());
#endif
    return true;
}

void NativeRenderer::SortRegionWrites() {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::SortRegionWrites}; // DIAG-SGT-023
    if (region_being_made.second != 0) return; // FIX-GT7-794: they wait until it is in the map
    // PERF-SGT-469
    if (!has_pending_region_writes.load(std::memory_order_acquire) ||
        !has_pending_region_writes.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    ++region_writes_sorted; // FEAT-SGT-094
    const bool mirror_diag=MirrorDiagnosticEnabled();
    // PERF-GT7-134: the lists taken are this thread's, kept from one call to the next, and the
    // pending ones get their emptied storage back: local lists freed both at every call (and the
    // pending ones grew again from nothing), ~0.4 ms a frame of the recorder in a GT7 race. A
    // nested call (none is known) takes lists of its own.
    static thread_local std::vector<std::pair<VAddr, VAddr>> kept_writes, kept_retirements;
    static thread_local u32 sort_depth = 0;
    std::vector<std::pair<VAddr, VAddr>> nested_writes, nested_retirements;
    auto& writes = sort_depth == 0 ? kept_writes : nested_writes;
    auto& stack_retirements = sort_depth == 0 ? kept_retirements : nested_retirements;
    ++sort_depth;
    SCOPE_EXIT {
        --sort_depth;
    };
    writes.clear();
    stack_retirements.clear();
    {
        std::scoped_lock lock{region_dirty_mutex};
        writes.swap(pending_region_writes);
        stack_retirements.swap(pending_stack_retirements);
    }
    for (const auto& [begin, end] : stack_retirements) DropMirrors(begin, end - begin);
    for (const auto& [begin, end] : writes) {
        if (!held_checks.empty()) NoteHeldWrite(begin, end); // PERF-GT7-720
        // PERF-GT7-003/006: regions do not overlap; start at the possible
        // predecessor and stop at the write's end instead of scanning the map.
        auto first = regions.upper_bound(begin);
        if (first != regions.begin() && std::prev(first)->second.end > begin) --first;
        for (auto it = first; it != regions.end() && it->second.begin < end; ++it) {
            Region& region = it->second;
            if (region.begin < end && region.end > begin) {
                for (VAddr page = std::max(begin, region.begin); page < std::min(end, region.end);
                     page += 4096) {
                    region.dirty_pages.push_back(page);
                }
                diag_region_marks[5].fetch_add(
                    (std::min(end, region.end) - std::max(begin, region.begin) + 4095) / 4096,
                    std::memory_order_relaxed); // DIAG-GTS-411
                region.dirty_sorted = false;
            }
        }
        // FIX-173: copies of pages no region holds are not needed.
        if (end - begin <= 64_KB) {
            std::scoped_lock lock{region_dirty_mutex};
            for (VAddr page = begin; page < end; page += 4096) {
                if (!RegionOver(page, 4096)) {
                    page_snapshots.erase(page);
                }
            }
        }
        // NAT-150: mirrors copy the pages in before their next use, unless the CPU wrote that
        // granule in another recent frame too: then the mirror goes and the granule is read in
        // place for a while.
        for (auto it = FirstMirror(begin); it != mirrors.end() && it->second.begin < end;) {
            Mirror& mirror = it->second;
            const VAddr from = std::max(begin, mirror.begin);
            const VAddr to = std::min(end, mirror.end);
            bool dynamic = false, again = false; // again: written a few frames ago, too (PERF-GT7-880)
            u64 blocked_granule=~u64{0},blocked_age=~u64{0};
            for (u64 granule = from >> 16; granule <= (to - 1) >> 16; ++granule) {
                const auto [written, first] = mirror_writes.try_emplace(granule, frame);
                if (!first && written->second != frame && frame - written->second < 600) {
                    dynamic = true, again |= frame - written->second <= 8;
                    if(mirror_diag && blocked_granule==~u64{0}) {blocked_granule=granule<<16;blocked_age=frame-written->second;}
                    dynamic_granules[granule] = frame;
                    ++dynamic_strikes[granule]; // PERF-GTS-386 (the mirror goes below: once a drop)
                }
                written->second = frame;
            }
#if !defined(NDEBUG)
            // FIX-184 (diagnosis, SHADGT_NATIVE_MIRROR_NODROP=1): CPU-written mirrors stay (their
            // pages are copied in at the next use as usual).
            static const bool no_drop = [] {
                const char* env = std::getenv("SHADGT_NATIVE_MIRROR_NODROP");
                return env && env[0] == '1';
            }();
            if (dynamic && no_drop) {
                dynamic = false;
            }
#endif
            // PERF-SGT-055 (SHADGT_NATIVE_MIRROR_KEEP_WRITTEN=1, off by default): as FIX-184's
            // diagnosis switch, in every build. A dropped mirror's range is read in place over PCIe
            // for up to five minutes (PERF-GTS-386); keeping it and copying the pages the CPU wrote
            // (about 1.3 MB a frame at Tokyo) cut GT7's GPU time in the rain pack from about 24 to
            // 19.5 ms a frame and PCIe reads by 10-20%, for about 1.2 ms more CPU time a frame
            // (more write faults) (Release, 2026-11-20).
            // PERF-GT7-193: on by default in GT7. Release, nsys, Tokyo rain pack: 43.7 fps against
            // 40.1-40.9 with it off, the GPU's time a frame about 17.2 ms against 20.8. In GT Sport
            // it cost: 50.2 against 55.8 fps at the same spot, GPU time a frame up from 9.7 to
            // 10.8 ms and the game's own threads about one core busier (the write faults); it stays
            // off there. SHADGT_NATIVE_MIRROR_KEEP_WRITTEN=0 or 1 overrides it in either game.
            static const bool keep_written = [] {
                const char* env = std::getenv("SHADGT_NATIVE_MIRROR_KEEP_WRITTEN");
                if (env && *env) return env[0] == '1';
                return Common::IsGt7();
            }();
            if (dynamic && keep_written) {
                dynamic = false;
            }
            const bool narrow = !dynamic && NarrowMirror(mirror, from, to, again); // PERF-GT7-880
            if (dynamic || narrow) {
                if(mirror_diag)NoteMirrorDiagnostic(MirrorCpuDrop,begin,end,mirror.begin,mirror.end,unmap_generation.load(),blocked_granule,blocked_age);
                mirror_bytes -= mirror.end - mirror.begin;
                NATIVE_DIAGNOSTIC(++stats.mirrors_dropped);
                StampBuffers(mirror.begin, mirror.end); // FEAT-SGT-084
                Native::MemoCountNow(Native::MemoMoveMirrorDrop);
                ++buffer_generation; // OPT-003
                buffer_log.Note(mirror.begin, mirror.end, true); // OPT-010
                retired_watch_ranges.emplace_back(mirror.begin, mirror.end);
                std::unique_lock map_lock{buffer_map_mutex};
                NoteOwnedMapChange(); // PERF-GT7-133
                it = mirrors.erase(it); // freed once the GPU is done with it
                RebuildMirrorIndex(); // PERF-SGT-046
                continue;
            }
            for (VAddr page = from; page < to; page += 4096) {
                mirror.dirty_pages.push_back(page);
            }
            ++it;
        }
    }
    if (mirror_writes.size() > 1'000'000) {
        mirror_writes.clear();
    }
}

std::map<VAddr, NativeRenderer::Region>::iterator NativeRenderer::FirstRegion(VAddr begin) {
    auto it = regions.upper_bound(begin);
    if (it != regions.begin() && std::prev(it)->second.end > begin) {
        --it;
    }
    return it;
}

std::map<VAddr, NativeRenderer::Mirror>::iterator NativeRenderer::FirstMirror(VAddr begin) {
    auto it = mirrors.upper_bound(begin);
    if (it != mirrors.begin() && std::prev(it)->second.end > begin) {
        --it;
    }
    return it;
}

// PERF-SGT-046: as RegionOver, a search of flat sorted copies of the mirrors' bounds instead of
// their tree (1.2-2.4% of GT7's recorder in Pro mode, 20-11).
void NativeRenderer::RebuildMirrorIndex() {
    mirror_begins.clear();
    mirror_ends.clear();
    mirror_ptrs.clear();
    mirror_begins.reserve(mirrors.size());
    mirror_ends.reserve(mirrors.size());
    mirror_ptrs.reserve(mirrors.size());
    for (auto& [begin, mirror] : mirrors) {
        mirror_begins.push_back(mirror.begin);
        mirror_ends.push_back(mirror.end);
        mirror_ptrs.push_back(&mirror);
    }
}

NativeRenderer::Mirror* NativeRenderer::MirrorHolding(VAddr address, u64 size) {
    const size_t i = size_t(std::upper_bound(mirror_begins.begin(), mirror_begins.end(), address) -
                            mirror_begins.begin());
    if (i == 0) {
        return nullptr;
    }
    return address >= mirror_begins[i - 1] && address + size <= mirror_ends[i - 1]
               ? mirror_ptrs[i - 1]
               : nullptr;
}

void NativeRenderer::NoteMirrorDiagnostic(u32 reason,u64 requested_begin,u64 requested_end,
                                          u64 expanded_begin,u64 expanded_end,u64 generation,
                                          u64 granule,u64 age) {
    auto& d=mirror_diagnostic;
    if(reason>=d.counts.size())return;
    ++d.counts[reason];
    // Preserve room for useful outcomes: common candidate insert/hit events
    // contribute counts but do not fill the bounded example list.
    if(reason<=MirrorCandidateSameFrame || d.example_count>=d.examples.size())return;
    for(u32 i=0;i<d.example_count;++i)if(d.examples[i].reason==reason)return;
    d.examples[d.example_count++]={reason,requested_begin,requested_end,expanded_begin,expanded_end,generation,granule,age};
}

bool NativeRenderer::IsDynamic(VAddr begin, VAddr end, u64* blocked_granule, u64* blocked_age) {
    constexpr u64 DynamicFrames = 600; // then the granule may be mirrored again
    if (dynamic_granules.empty()) {
        return false;
    }
    // PERF-GTS-386 (SHADGT_MIRROR_DROP_BACKOFF=1): memory the game keeps rewriting was mirrored
    // again every 600 frames, written, and dropped again: in a race about 15 mirrors a second
    // went that way (as many as granules left the list), each drop made the mirrors beside it
    // anew (up to 1.2 GB of copies in 10 s at Tokyo) and refused the 150 or so prepared draws
    // over it, 5 to 10% of all draws. Once a mirror is dropped its pages are no longer
    // watched, so later writes are not seen; instead a dropped granule is read in place for
    // 3600 frames (a minute at 60 fps), and for 19200 (about five minutes) once it was
    // dropped a second time. (Doubling from 600 frames took minutes to settle: after 70 s of
    // a race the drops had only fallen from 150 to 55 in 10 s.)
    static const bool backoff = [] {
        const char* env = std::getenv("SHADGT_MIRROR_DROP_BACKOFF");
        return !env || !*env || env[0] == '1'; // PERF-GTS-407: on unless set to something else
    }();
    for (u64 granule = begin >> 16; granule <= (end - 1) >> 16; ++granule) {
        const auto it = dynamic_granules.find(granule);
        if (it == dynamic_granules.end()) {
            continue;
        }
        u64 wait = DynamicFrames;
        if (backoff) {
            const auto strikes = dynamic_strikes.find(granule);
            wait = strikes != dynamic_strikes.end() && strikes->second > 1 ? DynamicFrames * 32
                                                                            : DynamicFrames * 6;
        }
        if (frame - it->second < wait) {
            if(blocked_granule)*blocked_granule=granule << 16;
            if(blocked_age)*blocked_age=frame-it->second;
            return true;
        }
        dynamic_granules.erase(it);
    }
    return false;
}

std::optional<std::pair<vk::Buffer, u64>> NativeRenderer::MirrorBuffer(VAddr address, u64 size) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::MirrorBuffer}; // DIAG-SGT-023
    g_mirror_miss = 0;
    static const bool enabled = [] {
        const char* env = std::getenv("SHADGT_NATIVE_MIRRORS");
        return !(env && env[0] == '0');
    }();
    if (!enabled || size == 0 || size > 64_MB) {
        g_mirror_miss = 1;
        return std::nullopt;
    }
    SortRegionWrites();
    Mirror* mirror = MirrorHolding(address, size);
    if (mirror && !mirror->dirty_pages.empty() && !Ctx().stream.list) {
        Begin(); // a new list makes the pending mirrors first (they can take this one in)
        mirror = MirrorHolding(address, size);
    }
    if (mirror && in_async && (!mirror->dirty_pages.empty() || !r.scheduler.IsFree(mirror->filled))) {
        // FIX-GT7-778: this list goes to the card before the graphics list that fills the mirror, and must not copy into
        // it either (the graphics may be reading it): read where it is.
        RytyVr::Events::Note("mirror not ready for compute", address, size);
        g_mirror_miss = 2;
        return std::nullopt;
    }
    if (mirror) {
        if (!RefreshMirror(*mirror)) {
            g_mirror_miss = 2;
            return std::nullopt;
        }
        mirror->Ask(address, size); // PERF-GT7-880
        mirror->used_frame = frame;
        NATIVE_DIAGNOSTIC(++stats.mirror_binds);
        Ctx().memo_kind = MemoKind::Mirror; // OPT-003
        Ctx().memo_mirror = mirror;
        return std::pair{vk::Buffer{Handle<VkBuffer_T>(mirror->buffer->NativeHandle())},
                         u64{address - mirror->begin}};
    }
    // Not mirrored: a range bound in an earlier frame too gets a mirror at the start of the next
    // list (read in place until then).
    const VAddr begin = Common::AlignDown(address, 4096);
    // FIX-180: mirrors reach 256 KB past the range they are made for (SHADGT_NATIVE_MIRROR_SLACK=
    // <KB> sets it, 0 as before). With mirrors cut at the range's end, Tokyo's world geometry
    // went missing for single frames in bursts, the sky colour showing through (Lance's
    // "vertex sky explosions"; 6-19 such frames a 450 s race, none with mirrors off). Mirror
    // contents matched guest memory on both the CPU (FIX-176) and the GPU (FIX-179) side and no
    // sampled draw read past its V#s (FIX-181), so the exact cause is still open; with the slack
    // the race had none (1 smaller jump in 13,000 frames), at the same speed (47-51 fps), with
    // about 105 bigger mirrors instead of 800.
    static const u64 slack = [] {
        const char* env = std::getenv("SHADGT_NATIVE_MIRROR_SLACK");
        return (env && *env ? std::strtoull(env, nullptr, 10) : u64{256}) * 1024;
    }();
    const u64 reach = slack != 0 ? r.memory->ClampRangeSize(address, size + slack) : size;
    const VAddr end = CutSlack(Common::AlignUp(address + size, 4096), Common::AlignUp(address + std::max(size, reach), 4096));
    if (mirror_candidates.size() > 65536) {
        mirror_candidates.clear(); // per-frame data at ever-new addresses
    }
    const auto [it, inserted] = mirror_candidates.try_emplace(begin, MirrorCandidate{end, frame});
    MirrorCandidate& candidate = it->second;
    const bool mirror_diag=MirrorDiagnosticEnabled();
    if (inserted) {
        if(mirror_diag)NoteMirrorDiagnostic(MirrorCandidateNew,address,address+size,begin,end,unmap_generation.load());
        g_mirror_miss = 3;
        return std::nullopt;
    }
    candidate.end = CutSlack(Common::AlignUp(address + size, 4096), std::max(candidate.end, end)); // PERF-GT7-880: an older end may reach too far
    if (candidate.frame == frame) {
        if(mirror_diag)NoteMirrorDiagnostic(MirrorCandidateSameFrame,address,address+size,begin,candidate.end,unmap_generation.load());
        g_mirror_miss = 4;
        return std::nullopt;
    }
    candidate.frame = frame; // looked at again next frame at the earliest
    u64 blocked_granule=~u64{0},blocked_age=~u64{0};
    if (IsDynamic(begin, candidate.end,mirror_diag?&blocked_granule:nullptr,mirror_diag?&blocked_age:nullptr)) {
        if(mirror_diag)NoteMirrorDiagnostic(MirrorCandidateDynamic,address,address+size,begin,candidate.end,unmap_generation.load(),blocked_granule,blocked_age);
        g_mirror_miss = 5;
        return std::nullopt;
    }
    pending_mirrors.emplace_back(begin, candidate.end);
    if(mirror_diag)NoteMirrorDiagnostic(MirrorCandidateQueued,address,address+size,begin,candidate.end,unmap_generation.load());
    mirror_candidates.erase(it);
    g_mirror_miss = 6;
    return std::nullopt;
}

// PERF-SGT-265 (SHADGT_COPIED_MIRRORS=0 off): with host imports refused (Wine/Proton, FIX-SGT-254)
// there is no imported memory to fill a mirror from, so there were no mirrors, and every bind of a
// read-only range copied it again (about 70% of the recorder in a GT7 race under Proton). Mirrors
// are then filled from the CPU's view of guest memory: all pages once, then those the game writes.
bool NativeRenderer::CopiedMirrors() const {
    static const bool enabled = [] {
        const char* env = std::getenv("SHADGT_COPIED_MIRRORS");
        return !(env && env[0] == '0');
    }();
    const auto* direct = r.buffer_cache.GetDirectMemory();
    return enabled && direct && direct->ImportsRefused();
}

bool NativeRenderer::RefreshMirror(Mirror& mirror) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::RefreshMirror}; // DIAG-SGT-023
    { Native::CpuStackRegistry::Lease lease{Native::CpuStacks()};
      if (!lease.Allowed(mirror.begin, mirror.end)) return false; }
    if (mirror.dirty_pages.empty()) {
        return true;
    }
    const VAddr mirror_begin = mirror.begin, mirror_end = mirror.end;
    Mirror* const original = &mirror;
    auto* direct = r.buffer_cache.GetDirectMemory();
    if (!direct) return false;
    const u64 generation = buffer_generation;
    Stream& s = Begin();
    if (buffer_generation != generation ||
        MirrorHolding(mirror_begin, mirror_end - mirror_begin) != original) return false;
    std::vector<VAddr> pages;
    pages.swap(mirror.dirty_pages);
    mirror.filled = r.scheduler.CurrentTick(); // FIX-GT7-778
    RytyVr::Events::Note("mirror refreshed", mirror.begin, pages.size());
    GlobalBarrier();
    const vk::Buffer dst{Handle<VkBuffer_T>(mirror.buffer->NativeHandle())};
    std::ranges::sort(pages);
    pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
    // PERF-SGT-055: consecutive pages are copied and watched again as one run (one ForEachPart and
    // one WatchPages each), not page by page: with CPU-written mirrors kept, about 330 pages a frame
    // came through here and WatchPages' protection changes were 2% of GT7's recorder.
    for (size_t i = 0; i < pages.size();) {
        const VAddr run_begin = pages[i];
        if (run_begin < mirror.begin || run_begin >= mirror.end) {
            ++i;
            continue;
        }
        size_t j = i + 1;
        while (j < pages.size() && pages[j] == pages[j - 1] + 4096 && pages[j] < mirror.end) {
            ++j;
        }
        const VAddr run_end = std::min<VAddr>(pages[j - 1] + 4096, mirror.end);
        // FIX-GT7-436 (SHADGT_MIRROR_BY_VALUE=0: off): the bytes as they are now, not as the card finds them when it
        // gets to the copy. In VR the game writes the frame after the next while the card is still at this one
        // (PERF-GT7-397): a mesh it writes anew by turns came out half old, half new for a picture.
        static const bool by_value = [] {
            const char* const env = std::getenv("SHADGT_MIRROR_BY_VALUE");
            return env && *env ? env[0] != '0' : RytyVr::Requested();
        }();
        const bool copied = CopiedMirrors() || // PERF-SGT-265
                            (by_value && !GpuWroteLately(frame, run_begin, run_end - run_begin));
        if (!copied) {
            if (!in_async) RytyVr::Early::Note(RytyVr::Early::LateCopy); // DIAG-GT7-910
            direct->ForEachPart(run_begin, run_end - run_begin,
                                [&](const VideoCore::Buffer& view, u64 view_offset, u64 offset,
                                    u64 bytes) {
                                    s.cmd.copyBuffer(
                                        view.Handle(), dst,
                                        vk::BufferCopy{.srcOffset = view_offset,
                                                       .dstOffset = run_begin - mirror.begin +
                                                                    offset,
                                                       .size = bytes});
                                });
        }
        {
            Native::CpuStackRegistry::Lease lease{Native::CpuStacks()};
            if (!lease.Allowed(mirror.begin, mirror.end)) {
                mirror.dirty_pages.insert(mirror.dirty_pages.end(), pages.begin(), pages.end());
                s.buffers_written = true;
                return false;
            }
            WatchPages(run_begin, run_end - run_begin);
        }
        if (copied) {
            // PERF-SGT-265: read after the pages are watched, so a write racing with the read
            // faults and leaves its page dirty for the next use.
            for (u64 offset = 0, size = run_end - run_begin; offset < size;) {
                const u64 bytes = NativeRegionUploadStep(size - offset, ChunkSize());
                const auto [upload, upload_offset, data] = Allocate(bytes, 4);
                if (!Core::RytyMemory::GuardedCopy(
                        data, reinterpret_cast<const void*>(run_begin + offset), bytes)) {
                    r.memory->CopySparseMemory(run_begin + offset, data, bytes);
                }
                s.cmd.copyBuffer(upload, dst,
                                 vk::BufferCopy{.srcOffset = upload_offset,
                                                .dstOffset = run_begin - mirror.begin + offset,
                                                .size = bytes});
                offset += bytes;
            }
        }
        for (u64 g = (run_begin - mirror.begin) / MirrorGranule;
             g <= (run_end - 1 - mirror.begin) / MirrorGranule && g < mirror.hashes.size();
             ++g) {
            mirror.hashes[g] = 0; // FIX-176
        }
        i = j;
    }
    s.buffers_written = true;
    NATIVE_DIAGNOSTIC(stats.mirror_refresh_pages += pages.size());
    return true;
}

void NativeRenderer::MakePendingMirrors() {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::MakePendingMirrors}; // DIAG-SGT-023
    if (pending_mirrors.empty() || !Ctx().stream.list) {
        return;
    }
    mirror_promotion_budget.BeginFrame(frame);
    const bool mirror_diag=MirrorDiagnosticEnabled();
    if (!mirror_promotion_budget.Available()) {
        if(mirror_diag)NoteMirrorDiagnostic(MirrorPromotionBudget,~u64{0},~u64{0},~u64{0},~u64{0},unmap_generation.load());
        return; // Later draws still bind the original imported guest ranges.
    }
    std::vector<std::pair<VAddr, VAddr>> pending;
    pending.swap(pending_mirrors);
    std::ranges::sort(pending);
    std::vector<std::pair<VAddr, VAddr>> ranges; // overlapping or touching ranges joined
    for (const auto& [begin, end] : pending) {
        if (!ranges.empty() && begin <= ranges.back().second) {
            ranges.back().second = std::max(ranges.back().second, end);
        } else {
            ranges.emplace_back(begin, end);
        }
    }
    // Resume at the saved address, including a range grown over that address.
    auto resume = std::lower_bound(ranges.begin(), ranges.end(), mirror_promotion_resume,
        [](const auto& range, VAddr address) { return range.first < address; });
    if (resume != ranges.begin() && std::prev(resume)->second > mirror_promotion_resume) --resume;
    if (resume == ranges.end()) resume = ranges.begin();
    std::rotate(ranges.begin(), resume, ranges.end());
    using MirrorWorker = AsyncMirrorBuffer<Native::Rhi::Buffer>;
    MirrorWorker::Request owner{};
    const auto snapshot = mirror_preparation->TrySnapshot(owner);
    if (snapshot == MirrorWorker::Snapshot::Busy) {
        pending_mirrors.insert(pending_mirrors.end(), ranges.begin(), ranges.end());
        return;
    }
    if (snapshot == MirrorWorker::Snapshot::Present && owner.generation == unmap_generation.load()) {
        const auto found = std::find_if(ranges.begin(), ranges.end(), [&](const auto& range) {
            return range.first <= owner.begin && owner.end <= range.second;
        });
        if (found != ranges.end()) std::rotate(ranges.begin(), found, ranges.end());
    }
    static const u64 budget = [] {
        const char* env = std::getenv("SHADGT_NATIVE_MIRROR_MB");
        return (env ? std::strtoull(env, nullptr, 10) : 1024) * 1_MB;
    }();
    auto* direct = r.buffer_cache.GetDirectMemory();
    Stream& s = Ctx().stream;
    bool copied = false;
    bool evicted = false;
    for (size_t range_index = 0; range_index < ranges.size(); ++range_index) {
        auto [begin, end] = ranges[range_index];
        // FIX-185 (diagnosis, SHADGT_NATIVE_MIRROR_REGION_GAP=<KB>): no mirror within that distance
        // of a region.
        static const u64 region_gap = [] {
            const char* env = std::getenv("SHADGT_NATIVE_MIRROR_REGION_GAP");
            return env && *env ? std::strtoull(env, nullptr, 10) * 1024 : u64{0};
        }();
        bool region_block=false,gap_block=false;
        u64 blocked_granule=~u64{0},blocked_age=~u64{0};
        if (!direct || (region_block=bool(RegionOver(begin, end - begin))) ||
            IsDynamic(begin,end,mirror_diag?&blocked_granule:nullptr,mirror_diag?&blocked_age:nullptr) ||
            (region_gap != 0 && (gap_block=bool(RegionOver(begin > region_gap ? begin - region_gap : 0,
                                           end - begin + 2 * region_gap))))) {
            if(mirror_diag)NoteMirrorDiagnostic(!direct?MirrorNoDirect:(region_block||gap_block)?MirrorPromotionRegion:MirrorPromotionDynamic,
                ~u64{0},~u64{0},begin,end,unmap_generation.load(),blocked_granule,blocked_age);
            continue; // shaders write there (the region holds it), or the CPU does
        }
        // The new mirror takes in the mirrors it overlaps.
        u64 taken = 0;
        for (auto it = FirstMirror(begin); it != mirrors.end() && it->second.begin < end; ++it) {
            begin = std::min(begin, it->second.begin);
            end = std::max(end, it->second.end);
            taken += it->second.end - it->second.begin;
        }
        // PERF-GTS-388 (SHADGT_MIRROR_ROUND_MB=<power of two>, 0 = off): a mirror made over
        // existing ones copies all they held again, and the game's vertex data grows a little
        // at a time: at Tokyo 105 to 207 of the 150 to 335 mirrors made in 10 s were such
        // regrowths, and 85 to 93% of the 460 to 1210 MB copied was in a mirror already
        // (DIAG-GTS-387); each also refuses the prepared draws over it. The range is widened
        // to that boundary, so the next ranges nearby are inside it. Only when the widened
        // range is mirrorable as a whole (mapped, no region, no CPU-written granule, no CPU
        // stack); else it is made as asked.
        static const u64 round = [] {
            const char* env = std::getenv("SHADGT_MIRROR_ROUND_MB");
            // PERF-GTS-407: 4 MB unless set (0 = off).
            const u64 mb = env && *env ? std::strtoull(env, nullptr, 10) : 4;
            return mb != 0 && (mb & (mb - 1)) == 0 && mb <= 64 ? mb * 1_MB : u64{0};
        }();
        if (round != 0 && direct) {
            const VAddr wide_begin = begin & ~(round - 1);
            const VAddr wide_end = (end + round - 1) & ~(round - 1);
            if ((wide_begin != begin || wide_end != end) && wide_end - wide_begin <= 256_MB &&
                (!CopiedMirrors() || // PERF-SGT-265: a copy needs mapped memory, not a view
                 r.memory->IsValidGpuMapping(wide_begin, wide_end - wide_begin)) &&
                !RegionOver(wide_begin, wide_end - wide_begin) &&
                !IsDynamic(wide_begin, wide_end, nullptr, nullptr) && !NarrowOver(wide_begin, wide_end)) {
                bool allowed;
                {
                    Native::CpuStackRegistry::Lease lease{Native::CpuStacks()};
                    allowed = lease.Allowed(wide_begin, wide_end);
                }
                auto outcome = VideoCore::DirectMemory::PartOutcome::Invalid;
                if (allowed) {
                    direct->TryForEachPart(wide_begin, wide_end - wide_begin, [] { return false; },
                        [](const VideoCore::Buffer&, u64, u64, u64) {}, &outcome);
                }
                if (outcome == VideoCore::DirectMemory::PartOutcome::Covered ||
                    (allowed && CopiedMirrors())) {
                    begin = wide_begin;
                    end = wide_end;
                    taken = 0;
                    for (auto it = FirstMirror(begin); it != mirrors.end() && it->second.begin < end;
                         ++it) {
                        begin = std::min(begin, it->second.begin);
                        end = std::max(end, it->second.end);
                        taken += it->second.end - it->second.begin;
                    }
                }
            }
        }
        if (end - begin > 256_MB) {
            continue;
        }
        if (SideStillWrites(begin, end)) { // PERF-SGT-496: its bytes are not all there yet; looked at again later
            pending_mirrors.emplace_back(ranges[range_index]);
            continue;
        }
        const bool copy_source = CopiedMirrors(); // PERF-SGT-265
        if (copy_source && !r.memory->IsValidGpuMapping(begin, end - begin)) {
            continue;
        }
        using PartOutcome = VideoCore::DirectMemory::PartOutcome;
        PartOutcome source_outcome = copy_source ? PartOutcome::Covered : PartOutcome::Invalid;
        const auto probe_start = std::chrono::steady_clock::now();
        if (!copy_source) {
            direct->TryForEachPart(begin, end - begin, [] { return false; },
                [](const VideoCore::Buffer&, u64, u64, u64) {}, &source_outcome);
        }
        mirror_promotion_budget.Account(std::chrono::steady_clock::now() - probe_start);
        if (source_outcome != PartOutcome::Covered) {
            if (mirror_diag) {
                NoteMirrorDiagnostic(MirrorSourceNotCalled, ~u64{0}, ~u64{0}, begin, end, unmap_generation.load());
                ++mirror_diagnostic.source_outcomes[source_outcome == PartOutcome::Busy ? 1 :
                                                    source_outcome == PartOutcome::MissingCoverage ? 0 : 2];
            }
            bool budget_denied = false;
            bool warm_queued = false;
            if (source_outcome == PartOutcome::MissingCoverage && mirror_promotion_budget.Available()) {
                const auto warm_start = std::chrono::steady_clock::now();
                if (mirror_diag) ++mirror_diagnostic.warm_attempts;
                warm_queued = mirror_preparation->TryPrepare({begin, end, unmap_generation.load()}, [&] {
                    if (!mirror_promotion_budget.TryStart(end - begin)) { budget_denied = true; return false; }
                    return true;
                });
                if (mirror_diag && warm_queued) ++mirror_diagnostic.warm_queued;
                mirror_promotion_budget.Account(std::chrono::steady_clock::now() - warm_start);
            }
            pending_mirrors.emplace_back(ranges[range_index]);
            if (source_outcome == PartOutcome::Busy || warm_queued || budget_denied || !mirror_promotion_budget.Available()) {
                const size_t next = range_index + 1;
                mirror_promotion_resume = source_outcome == PartOutcome::Busy || warm_queued || budget_denied ?
                    ranges[range_index].first : (next < ranges.size() ? ranges[next].first : ranges[0].first);
                pending_mirrors.insert(pending_mirrors.end(), ranges.begin() + next, ranges.end());
                break;
            }
            continue;
        }
        if (!mirror_promotion_budget.TryStart(end - begin)) {
            if(mirror_diag)NoteMirrorDiagnostic(MirrorPromotionBudget,~u64{0},~u64{0},begin,end,unmap_generation.load());
            // Preserve the original ranges, not pointers into mutable mirror
            // storage. Mapping, CPU/GPU writes and overlaps are checked again
            // when a later frame has budget. Nothing incomplete is published.
            mirror_promotion_resume = ranges[range_index].first;
            pending_mirrors.insert(pending_mirrors.end(), ranges.begin() + range_index,
                                   ranges.end());
            break;
        }
        const auto promotion_start = std::chrono::steady_clock::now();
        struct AccountPromotion {
            OptionalMirrorBudget& budget;
            std::chrono::steady_clock::time_point start;
            ~AccountPromotion() { budget.Account(std::chrono::steady_clock::now() - start); }
        } account_promotion{mirror_promotion_budget, promotion_start};
        Native::SlowCallTrace<7> promotion_trace{true, "geometry-promotion",
            {"evict", "try-ready-copy", "unused", "retire-overlaps", "unused", "watch", "publish"}};
        promotion_trace.Next(0, begin, end - begin);
        if (mirror_bytes - taken + (end - begin) > budget && !evicted) {
            // Mirrors unused for two seconds go first.
            evicted = true;
            std::unique_lock map_lock{buffer_map_mutex}; // OPT-010
            for (auto it = mirrors.begin(); it != mirrors.end();) {
                if (it->second.used_frame + 120 < frame &&
                    !(it->second.begin < end && it->second.end > begin)) {
                    mirror_bytes -= it->second.end - it->second.begin;
                    NATIVE_DIAGNOSTIC(++stats.mirrors_evicted);
                    StampBuffers(it->second.begin, it->second.end); // FEAT-SGT-084
                    Native::MemoCountNow(Native::MemoMoveMirrorEvict);
                    ++buffer_generation;
                    buffer_log.Note(it->second.begin, it->second.end, true);
                    retired_watch_ranges.emplace_back(it->second.begin, it->second.end);
                    NoteOwnedMapChange(); // PERF-GT7-133
                    it = mirrors.erase(it);
                } else {
                    ++it;
                }
            }
            RebuildMirrorIndex(); // PERF-SGT-046
        }
        if (mirror_bytes - taken + (end - begin) > budget) {
            NATIVE_DIAGNOSTIC(++stats.mirror_over_budget);
            if(mirror_diag)NoteMirrorDiagnostic(MirrorPromotionCapacity,~u64{0},~u64{0},begin,end,unmap_generation.load());
            continue;
        }
        promotion_trace.Next(1);
        std::unique_ptr<Native::Rhi::Buffer> buffer;
        MirrorWorker::Observation observation=MirrorWorker::Observation::None;
        bool source_callback=false;
        // Source views and destination must both be ready. Neither mutex may
        // make the recorder wait; a miss preserves the imported-buffer path.
        // PERF-SGT-265: nothing to copy from here; the new mirror starts with every page dirty
        // and RefreshMirror fills it before its first use.
        if (copy_source) {
            buffer = device->CreateBuffer({.size = end - begin,
                .usage = Native::Rhi::BufferUsageStorage | Native::Rhi::BufferUsageVertex |
                         Native::Rhi::BufferUsageIndex | Native::Rhi::BufferUsageTransferSrc |
                         Native::Rhi::BufferUsageTransferDst,
                .memory = Native::Rhi::MemoryKind::DeviceLocal,
                .name = "native mirror"});
            if (!buffer) continue;
        }
        const bool ready = copy_source || direct->TryForEachPart(begin, end - begin, [&] {
            source_callback=true;
            buffer = mirror_preparation->TryAcquire(
                {begin, end, unmap_generation.load()},&observation);
            return bool(buffer);
        }, [&](const VideoCore::Buffer& view, u64 view_offset, u64 offset, u64 bytes) {
            const vk::Buffer dst{Handle<VkBuffer_T>(buffer->NativeHandle())};
            s.cmd.copyBuffer(view.Handle(), dst, vk::BufferCopy{
                .srcOffset = view_offset, .dstOffset = offset, .size = bytes});
            RytyVr::Early::Note(RytyVr::Early::NewMirror); // PERF-GT7-769
        });
        if(mirror_diag) {
            u32 why=MirrorAcquirePending;
            switch(observation) {
            case MirrorWorker::Observation::None: why=MirrorAcquireInvalid;break;
            case MirrorWorker::Observation::Busy: why=MirrorAcquireBusy;break;
            case MirrorWorker::Observation::Queued: why=MirrorAcquireQueued;break;
            case MirrorWorker::Observation::Pending: why=MirrorAcquirePending;break;
            case MirrorWorker::Observation::Ready: why=MirrorAcquireReady;break;
            case MirrorWorker::Observation::Reused: why=MirrorAcquireReused;break;
            case MirrorWorker::Observation::DiscardSize: why=MirrorDiscardSize;break;
            case MirrorWorker::Observation::DiscardGeneration: why=MirrorDiscardGeneration;break;
            }
            if(!source_callback)why=MirrorSourceNotCalled;
            NoteMirrorDiagnostic(why,~u64{0},~u64{0},begin,end,unmap_generation.load());
        }
        if (!ready) {
            pending_mirrors.emplace_back(ranges[range_index]);
            if (!source_callback || observation == MirrorWorker::Observation::Queued ||
                observation == MirrorWorker::Observation::Pending ||
                observation == MirrorWorker::Observation::Busy ||
                observation == MirrorWorker::Observation::DiscardSize ||
                observation == MirrorWorker::Observation::DiscardGeneration) {
                mirror_promotion_resume = ranges[range_index].first;
                pending_mirrors.insert(pending_mirrors.end(), ranges.begin() + range_index + 1,
                                       ranges.end());
                break;
            }
            continue;
        }
        // Copies are already recorded; retain their destination on a conflict.
        std::unique_lock map_lock{buffer_map_mutex};
        Native::CpuStackRegistry::Lease stack_lease{Native::CpuStacks()};
        if (!stack_lease.Allowed(begin, end)) {
            s.keep.push_back(std::move(buffer));
            s.buffers_written = true;
            continue;
        }

        if(observation==MirrorWorker::Observation::Reused)NATIVE_DIAGNOSTIC(++stats.mirror_cross_address_reuses);
        if(mirror_diag)NoteMirrorDiagnostic(MirrorPromotionSuccess,~u64{0},~u64{0},begin,end,unmap_generation.load());
        promotion_trace.Next(3);
        StampBuffers(begin, end); // FEAT-SGT-084 (with the mirrors it takes in, all inside)
        Native::MemoCountNow(Native::MemoMovePromote);
        ++buffer_generation; // Only actual map changes invalidate prepared draws.
        {
            for (auto it = FirstMirror(begin); it != mirrors.end() && it->second.begin < end;) {
                mirror_bytes -= it->second.end - it->second.begin;
                retired_watch_ranges.emplace_back(it->second.begin, it->second.end);
                NoteOwnedMapChange(); // PERF-GT7-133
                it = mirrors.erase(it); // freed once the GPU is done with it
            }
            RebuildMirrorIndex(); // PERF-SGT-046
        }
        buffer_log.Note(begin, end, true); // OPT-010 (PERF-GTS-405: with the mirrors it took in)
        // Copy commands were recorded under the source-view guard above;
        // allocation and bounded import warming happened on the worker.
        // CPU writes to it from now on are copied in before its next use.
        promotion_trace.Next(5);
        WatchPages(begin, end - begin);
        NoteHistory(begin, end - begin, 12, 0); // DIAG-187 (diagnosis)
        mirror_bytes += end - begin;
        NATIVE_DIAGNOSTIC(++stats.mirrors_made);
        NATIVE_DIAGNOSTIC(stats.mirror_made_bytes += end - begin);
        // DIAG-GTS-387: how much of what is copied was in a mirror already.
        NATIVE_DIAGNOSTIC(stats.mirrors_regrown += taken != 0);
        NATIVE_DIAGNOSTIC(stats.mirror_retaken_bytes += taken);
        NATIVE_DIAGNOSTIC(stats.mirror_largest = std::max<u64>(stats.mirror_largest, end - begin));
        promotion_trace.Next(6);
        std::vector<VAddr> unfilled; // PERF-SGT-265
        if (copy_source) {
            unfilled.reserve((end - begin) / 4096);
            for (VAddr page = begin; page < end; page += 4096) unfilled.push_back(page);
        }
        NoteOwnedMapChange(); // PERF-GT7-133
        mirrors.emplace(begin, Mirror{.begin = begin,
                                      .end = end,
                                      .buffer = std::move(buffer),
                                      .dirty_pages = std::move(unfilled),
                                      .used_frame = frame,
                                      .filled = r.scheduler.CurrentTick(),
                                      .asked = std::make_unique<std::atomic<u64>[]>(((end - begin) >> 18) + 1)}); // PERF-GT7-880
        RytyVr::Events::Note("mirror made", begin, end);
        RytyVr::Events::Note("  taken in", begin, taken);
        RebuildMirrorIndex(); // PERF-SGT-046
        copied = true;
    }
    if (copied) {
        s.buffers_written = true; // the next draw waits for the copies
    }
}

/// FIX-GT7-831 (SHADGT_MIRROR_CARD_WRITES=1: as before): the card writes this range in guest memory. The mirror over it goes,
/// and at the second time within 600 frames none is made there for a while (IsDynamic). In some sessions a buffer of 0x108 bytes the rain's programs read lay less
/// than the slack (FIX-180, 256 KB) before one the card writes every frame: its mirror was made and dropped again and again,
/// a "new mirror" in 48 to 100 % of all frames, each held until the card was done with it (PERF-GT7-769).
/// PERF-SGT-502: in the headset only, unless the switch says otherwise. On a monitor what has no mirror is read over PCIe: with this and
/// PERF-GT7-880 a dry race on an RTX 4070 Laptop, the card the limit, took 8.7 ms a picture, without the two 7.8 (one start each; the
/// version before both 8.1), and one in the rain 13.6 and 12.9. Which of the two it is was not looked at.
void NativeRenderer::DropMirrorsCardWrites(VAddr address, u64 size) {
    static const bool again = [] {
        const char* env = std::getenv("SHADGT_MIRROR_CARD_WRITES");
        return env && *env ? env[0] == '1' : !Common::VrAsked();
    }();
    const auto it = FirstMirror(address);
    if (it == mirrors.end() || it->second.begin >= address + size) return;
    for (auto at = it; !again && at != mirrors.end() && at->second.begin < address + size; ++at) {
        const VAddr from = std::max(address, at->second.begin), to = std::min(address + size, at->second.end);
        if (from >= to || to - from > 4_MB) continue;
        for (u64 granule = from >> 16; granule <= (to - 1) >> 16; ++granule) {
            const auto [last, first] = card_mirror_writes.try_emplace(granule, frame);
            if (!first && last->second != frame && frame - last->second < 600) { // not at its first: that may be the only one
                dynamic_granules[granule] = frame;
                ++dynamic_strikes[granule];
            }
            last->second = frame;
        }
    }
    if (card_mirror_writes.size() > 100'000) card_mirror_writes.clear();
    DropMirrors(address, size);
}

void NativeRenderer::DropMirrors(VAddr address, u64 size, u32 diagnostic_reason) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::DropMirrors}; // DIAG-SGT-023
    for (auto it = FirstMirror(address); it != mirrors.end() && it->second.begin < address + size;) {
        if(diagnostic_reason!=~u32{0} && MirrorDiagnosticEnabled())
            NoteMirrorDiagnostic(diagnostic_reason,address,address+size,it->second.begin,it->second.end,unmap_generation.load());
        mirror_bytes -= it->second.end - it->second.begin;
        StampBuffers(it->second.begin, it->second.end); // FEAT-SGT-084
        Native::MemoCountNow(Native::MemoMoveMirrorDrop);
        ++buffer_generation; // OPT-003
        buffer_log.Note(it->second.begin, it->second.end, true); // OPT-010
        retired_watch_ranges.emplace_back(it->second.begin, it->second.end);
        RytyVr::Events::Note("mirror dropped", it->second.begin, it->second.end);
        std::unique_lock map_lock{buffer_map_mutex};
        NoteOwnedMapChange(); // PERF-GT7-133
        it = mirrors.erase(it); // freed once the GPU is done with it
        RebuildMirrorIndex(); // PERF-SGT-046
    }
}

bool NativeRenderer::PrepareRegionWriteback(WritebackPlan& plan,
    std::span<const std::pair<VAddr, u64>> writes, bool shader) {
    return Native::PrepareWritebackOperation(plan, writes, [&](auto& candidate, const auto& range) {
        candidate.region_generation = regions_taken_in;
        return PrepareRegionWritebackRange(candidate, std::span{&range, 1}, shader);
    });
}

bool NativeRenderer::PrepareRegionWritebackRange(WritebackPlan& plan,
    std::span<const std::pair<VAddr, u64>> writes, bool shader) {
    plan.shader = shader;
    if (!NativeRegionWritebackEnabled()) return true;
    // PERF-GT7-842: a range names each page once, so its pages are looked for among those of the ranges before it only. Each was
    // compared with every page so far: SUGO's culling took 73 us a job where its tables spanned many (9 to 15 us else).
    const bool once = shader && writes.size() == 1;
    const std::size_t parts_before = plan.parts.size(), forget_before = plan.forget_pages.size();
    const auto planned_before = [&](VAddr base, VAddr page) {
        return Native::WritebackPageAlreadyPlanned(std::span{plan.parts}.first(once ? parts_before : plan.parts.size()), base, page);
    };
#ifdef RYGT_VR_DEV
    struct Told { // how large the plans are and what they take
        const WritebackPlan& plan;
        std::size_t parts, forget;
        u64 bytes;
        bool shader;
        std::chrono::steady_clock::time_point from = std::chrono::steady_clock::now();
        ~Told() {
            static u64 calls = 0, pages = 0, forgotten = 0, ns = 0, most = 0, size = 0;
            static auto since = from;
            if (!shader) return;
            const auto now = std::chrono::steady_clock::now();
            const u64 took = std::chrono::nanoseconds(now - from).count();
            ++calls, pages += plan.parts.size() - parts, ns += took, size += bytes;
            if (plan.forget_pages.size() > forget) forgotten += plan.forget_pages.size() - forget;
            most = std::max(most, took);
            if (now - since < std::chrono::seconds(5)) return;
            std::fprintf(stderr, "[plan] %llu ranges a second, %llu KB, %.1f parts, %.1f forgotten, %llu ns each, at most %llu\n",
                         (unsigned long long)calls / 5, (unsigned long long)(size / calls >> 10), double(pages) / calls, double(forgotten) / calls,
                         (unsigned long long)(ns / calls), (unsigned long long)most);
            calls = pages = forgotten = ns = most = size = 0;
            since = now;
        }
    } told{plan, parts_before, forget_before, writes.empty() ? 0 : writes[0].second, shader};
#endif
    auto* direct = r.buffer_cache.GetDirectMemory();
    const u64 alignment = r.instance.StorageMinAlignment();
    try {
        for (const auto [address, size] : writes) {
            if (!size) continue;
            if (address > UINT64_MAX - size) return false;
            const VAddr end = address + size;
            auto it = regions.upper_bound(address);
            if (it != regions.begin() && std::prev(it)->second.end > address) --it;
            for (; it != regions.end() && it->second.begin < end; ++it) {
                Region& region = it->second;
                const VAddr from = std::max(address, region.begin), to = std::min(end, region.end);
                if (from >= to) continue;
                if (to - from > 4_MB) {
                    for (const auto [page, recent_frame] : *region.cpu_pages) {
                        if (page < to && page + 4096 > from && frame >= recent_frame &&
                            frame - recent_frame <= 600)
                            plan.forget_pages.emplace_back(region.begin, page);
                    }
                    if (NativeInplaceWritebackEnabled())
                        plan.skipped_listed |= std::ranges::any_of(NativeInplaceRanges(),
                            [&](const auto& range) { return from < range.second && range.first < to; });
                    continue;
                }
                std::size_t before_index = plan.before.size();
                for (VAddr page = Common::AlignDown(from, 4096); page < to; page += 4096) {
                    const auto known = region.cpu_pages->find(page);
                    bool recent = known != region.cpu_pages->end() && frame >= known->second && frame - known->second <= 600;
#ifdef RYGT_VR_DEV
                    recent |= all_pages_recent; // PERF-GT7-861
#endif
                    const bool listed = NativeInplaceWritebackEnabled() &&
                        std::ranges::any_of(NativeInplaceRanges(), [&](const auto& range) {
                            return page < range.second && range.first < page + 4096 &&
                                   from < range.second && range.first < to;
                        });
                    if (!recent && !listed) continue;
                    if (shader && planned_before(region.begin, page)) continue;
                    const auto forget = [&] {
                        const auto forgotten = plan.forget_pages.begin() + (once ? forget_before : plan.forget_pages.size());
                        if (recent && std::find(plan.forget_pages.begin(), forgotten, std::pair{region.begin, page}) == forgotten)
                            plan.forget_pages.emplace_back(region.begin, page);
                        plan.skipped_listed |= listed;
                    };
                    const bool by_cpu = CpuWriteback(); // FIX-SGT-266
                    if (by_cpu ? shader && !(page >= region.begin && page + 4096 <= region.end)
                               : Native::RegionWritebackNeedsFallback(
                                     to - from, direct != nullptr, shader,
                                     writeback_pipeline != nullptr,
                                     device->Caps().max_push_bindings >= 3,
                                     page >= region.begin && page + 4096 <= region.end)) {
                        forget();
                        continue;
                    }
                    const VAddr part_begin = shader ? page : std::max(page, from);
                    const VAddr part_end = shader ? page + 4096 : std::min(page + 4096, to);
                    const u64 part_size = part_end - part_begin;
                    std::optional<std::vector<VideoCore::DirectMemory::LeasedPart>> parts;
                    if (!by_cpu) {
                        if (!direct->EnsureImported(part_begin, part_size)) { forget(); continue; }
                        parts = direct->PlanLeasedParts(part_begin, part_size,
                                                        shader ? alignment : 4, shader ? 16 : 4);
                        if (!parts) { forget(); continue; }
                    }
                    if (shader && before_index == plan.before.size()) {
                        const VAddr snapshot_begin = Common::AlignDown(from, 4096);
                        if (to > UINT64_MAX - 4095) { forget(); continue; }
                        const VAddr snapshot_end = Common::AlignUp(to, 4096);
                        if (snapshot_begin < region.begin || snapshot_end > region.end ||
                            (snapshot_begin - region.begin) % 4) { forget(); continue; }
                        const u64 class_size = std::max<u64>(std::bit_ceil(snapshot_end - snapshot_begin), 64_KB);
                        auto* semaphore = r.scheduler.GetWorkSemaphore();
                        auto copy = snapshot_pool.Take(class_size, semaphore->KnownGpuTick());
                        if (!copy) copy = device->CreateBuffer({.size = class_size,
                            .usage = Native::Rhi::BufferUsageStorage | Native::Rhi::BufferUsageTransferDst,
                            .memory = Native::Rhi::MemoryKind::DeviceLocal, .name = "native write-back before"});
                        if (!copy) { forget(); continue; }
                        plan.before.push_back({.address = address, .begin = snapshot_begin,
                            .end = snapshot_end, .size = size, .copy = std::move(copy)});
                    }
                    if (by_cpu) {
                        // FIX-SGT-266: no imported buffer; guest_offset holds the guest address.
                        plan.parts.push_back({region.begin, page, part_begin - region.begin,
                            shader ? part_begin - plan.before[before_index].begin : 0, part_begin,
                            part_size, region.buffer.get(), nullptr, nullptr, before_index});
                        continue;
                    }
                    const auto first_part = plan.parts.size();
                    bool complete = true;
                    for (auto& part : *parts) {
                        const u64 region_offset = part_begin - region.begin + part.range_offset;
                        const u64 before_offset = shader ? part_begin - plan.before[before_index].begin + part.range_offset : 0;
                        if (region_offset % (shader ? alignment : 4) ||
                            (shader && before_offset % alignment)) { complete = false; break; }
                        auto guest = device->WrapBuffer(reinterpret_cast<u64>(static_cast<VkBuffer>(part.buffer)), part.view_size);
                        if (!guest) { complete = false; break; }
                        plan.parts.push_back({region.begin, page, region_offset, before_offset,
                            part.view_offset, part.size, region.buffer.get(), std::move(guest),
                            std::move(part.lease), before_index});
                    }
                    if (!complete) {
                        plan.parts.resize(first_part);
                        if (shader && plan.before.size() == before_index + 1 &&
                            std::ranges::none_of(plan.parts, [&](const auto& item) { return item.before_index == before_index; }))
                            plan.before.pop_back();
                        forget();
                    }
                }
            }
        }
        if (once) { // its own pages are one or the other already
            const std::span own = std::span{plan.parts}.subspan(parts_before);
            plan.forget_pages.erase(std::remove_if(plan.forget_pages.begin(), plan.forget_pages.begin() + forget_before, [&](const auto& page) {
                return Native::WritebackPageAlreadyPlanned(own, page.first, page.second);
            }), plan.forget_pages.begin() + forget_before);
        } else {
            std::erase_if(plan.forget_pages, [&](const auto& page) {
                return Native::WritebackPageAlreadyPlanned(plan.parts, page.first, page.second);
            });
        }
        Native::ReserveAdditional(Ctx().stream.writeback_plan_leases, 2);
        Native::ReserveAdditional(Ctx().stream.pooled_snapshots, plan.before.size());
        std::unordered_set<VAddr> pending_nodes;
        for (const auto& part : std::span{plan.parts}.subspan(once ? parts_before : 0)) {
            auto found = regions.find(part.region_begin);
            if (found == regions.end() || found->second.buffer.get() != part.region_buffer) return false;
            auto& gpu_pages = *found->second.gpu_pages;
            const auto needed = gpu_pages.size() + plan.parts.size();
            if (needed > gpu_pages.bucket_count() * gpu_pages.max_load_factor())
                gpu_pages.reserve(std::max(needed, gpu_pages.size() * 2 + 8));
            const auto marks = std::span{plan.marks}.last(once ? std::min<std::size_t>(plan.marks.size(), 1) : plan.marks.size());
            const bool already_planned = std::ranges::any_of(marks, [&](const auto& mark) { // (a page's parts stand together)
                return mark.region_begin == part.region_begin && mark.node.value() == part.page;
            });
            if (!already_planned) {
                pending_nodes.insert(part.page);
                plan.marks.push_back({part.region_begin, pending_nodes.extract(part.page)});
            }
        }
        return true;
    } catch (...) { return false; }
}

void NativeRenderer::RecordRegionSnapshots(const std::shared_ptr<WritebackPlan>& owner) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::RegionPlan}; // DIAG-SGT-023
    auto& plan = *owner;
    if (plan.before.empty()) return;
    Stream& s = Begin();
    GlobalBarrier();
    try { Native::ReserveAdditional(s.writeback_plan_leases, 2); }
    catch (...) { UNREACHABLE_MSG("native writeback stream retention allocation failed"); }
    RetainRegionPlan(owner);
    try { Native::ReserveAdditional(s.pooled_snapshots, plan.before.size()); }
    catch (...) { UNREACHABLE_MSG("native region snapshot retention allocation failed"); }
    for (auto& before : plan.before) {
        auto* region = RegionOver(before.begin, before.end - before.begin);
        if (!region || before.begin < region->begin || before.end > region->end)
            UNREACHABLE_MSG("native writeback region changed after preflight");
        s.cmd.copyBuffer(vk::Buffer{Handle<VkBuffer_T>(region->buffer->NativeHandle())},
            vk::Buffer{Handle<VkBuffer_T>(before.copy->NativeHandle())},
            vk::BufferCopy{.srcOffset = before.begin - region->begin, .dstOffset = 0,
                           .size = before.end - before.begin});
        before.recorded_copy = before.copy.get();
    }
    const vk::MemoryBarrier2 copied{
        .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
        .srcAccessMask = vk::AccessFlagBits2::eTransferRead | vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite};
    s.cmd.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &copied});
}

void NativeRenderer::RetainRegionPlan(const std::shared_ptr<WritebackPlan>& plan) {
    if (!plan || plan->parts.empty()) return;
    ValidateRegionPlan(*plan);
    Stream& s = Begin();
    if (s.writeback_plan_leases.size() == s.writeback_plan_leases.capacity())
        UNREACHABLE_MSG("native region writeback retention was not preallocated");
    s.writeback_plan_leases.push_back(plan);
}

bool NativeRenderer::RegionPlanValid(const WritebackPlan& plan) const {
    if (plan.region_generation != regions_taken_in) return false;
    for (const auto& part : plan.parts) {
        const auto found = regions.find(part.region_begin);
        if (found == regions.end() || found->second.buffer.get() != part.region_buffer) return false;
    }
    for (const auto [base, page] : plan.forget_pages) {
        const auto found = regions.find(base);
        if (found == regions.end() || page < found->second.begin || page >= found->second.end) return false;
    }
    return true;
}

void NativeRenderer::ValidateRegionPlan(const WritebackPlan& plan) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::RegionPlan}; // DIAG-SGT-023
    if (!RegionPlanValid(plan)) UNREACHABLE_MSG("native region changed after writeback preflight");
}

void NativeRenderer::ApplyRegionWritebackFallback(WritebackPlan& plan) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::RegionPlan}; // DIAG-SGT-023
    if (!plan.forget_pages.empty()) {
        std::scoped_lock lock{region_dirty_mutex};
        Native::ForgetWritebackPages(plan.forget_pages, [&](const auto& entry) {
            const auto [base, page] = entry;
            if (auto found = regions.find(base); found != regions.end()) found->second.cpu_pages->erase(page);
            cpu_recent_pages.erase(page);
        });
    }
    if (plan.skipped_listed) {
        static std::atomic<u32> skipped{};
        if (Sample(skipped)) LOG_WARNING(Render_Vulkan, "native listed-region writeback unavailable for this operation");
        plan.skipped_listed = false;
    }
}

void NativeRenderer::RecordRegionWriteback(const std::shared_ptr<WritebackPlan>& owner) {
    if (!owner) return;
    auto& plan = *owner;
    if (plan.parts.empty()) return;
    Stream& s = Begin();
    RetainRegionPlan(owner);
    GlobalBarrier();
    GpuNote(s, [&](std::string& note) { // DIAG-GT7-749
        note += fmt::format(" back {:x} x{}", plan.parts.front().page, plan.parts.size());
    });
    for (auto& mark : plan.marks) {
        auto found = regions.find(mark.region_begin);
        if (found == regions.end()) UNREACHABLE_MSG("native writeback region changed after preflight");
        found->second.gpu_pages->insert(std::move(mark.node));
    }
    static const bool combine_pages = [] {
        const char* env = std::getenv("SHADGT_COMBINE_WRITEBACK_PAGES"); // PERF-SGT-226
        return !(env && env[0] == '0' && env[1] == '\0');
    }();
    RecordCpuWriteback(plan); // FIX-SGT-266: the parts without an imported buffer
    for (size_t i = 0; i < plan.parts.size();) {
        auto& part = plan.parts[i];
        if (!part.guest) {
            ++i;
            continue;
        }
        u64 bytes = part.size;
        size_t end = i + 1;
        if (combine_pages && plan.shader) {
            while (end < plan.parts.size() && plan.parts[end].guest &&
                   Native::ExtendShaderWriteback(part, bytes, plan.parts[end])) {
                bytes += plan.parts[end++].size;
            }
        }
        for (; i < end; ++i) {
            const auto& page = plan.parts[i];
            SnapshotLease::MarkUnsafe(page.page, 4096, 16);
            NoteGpuWrite(frame, page.page, 4096); // PERF-SGT-247
            DropGathers(page.page, 4096);         // FIX-SGT-282
            auto found = regions.find(page.region_begin);
            if (found == regions.end() || found->second.buffer.get() != page.region_buffer)
                UNREACHABLE_MSG("native writeback region changed after preflight");
        }
        if (plan.shader) {
            auto* snapshot = plan.before[part.before_index].recorded_copy;
            const std::array<Native::Rhi::Binding, 3> inputs{{
                {.slot = 0, .type = Native::Rhi::BindingType::StorageBuffer, .buffer = part.region_buffer,
                 .offset = part.region_offset, .size = bytes},
                {.slot = 1, .type = Native::Rhi::BindingType::StorageBuffer, .buffer = snapshot,
                 .offset = part.before_offset, .size = bytes},
                {.slot = 2, .type = Native::Rhi::BindingType::StorageBuffer, .buffer = part.guest.get(),
                 .offset = part.guest_offset, .size = bytes}}};
            const u32 count = static_cast<u32>(bytes / 16);
            s.list->BindPipeline(writeback_pipeline.get());
            s.list->PushBindings(inputs);
            s.list->PushConstants(0, std::span<const u8>{reinterpret_cast<const u8*>(&count), sizeof(count)});
            s.list->Dispatch((count + 63) / 64, 1, 1);
        } else {
            s.cmd.copyBuffer(vk::Buffer{Handle<VkBuffer_T>(part.region_buffer->NativeHandle())},
                vk::Buffer{Handle<VkBuffer_T>(part.guest->NativeHandle())},
                vk::BufferCopy{.srcOffset = part.region_offset, .dstOffset = part.guest_offset, .size = part.size});
        }
    }
    s.pipelines.Invalidate();
    s.buffers_written = true;
    for (auto& before : plan.before) {
        if (s.pooled_snapshots.size() == s.pooled_snapshots.capacity()) break;
        s.pooled_snapshots.push_back(std::move(before.copy));
    }
}

// PERF-GT7-833 (SHADGT_GT7_CULL_WRITEBACK=0: each job on its own, as before): GT7's culling 0x5972569e runs once a mesh. All jobs of
// a round write the same two tables, and the game asks for no order between them, but the tables share pages with what its CPU
// writes: each job got a snapshot before it, a comparison with guest memory after it and three full barriers. 15 jobs a frame at
// Suzuka, 400 at GT7 1.73's SUGO, one after the other at 28 us each: 15 ms of the compute queue, and the graphics waited for it
// some 8 to 11 ms a frame. The write-back is held now until anything but the next job of the round comes (GlobalBarrierWith).
void NativeRenderer::HoldWriteback(Stream& s, DrawBindings& b) {
    const auto plan = std::exchange(b.region_writeback, nullptr);
    if (!plan || plan->parts.empty()) return;
    for (auto& mark : plan->marks) { // the pages are the card's from now on, as after the write-back
        const auto found = regions.find(mark.region_begin);
        if (found == regions.end()) UNREACHABLE_MSG("native writeback region changed after preflight");
        found->second.gpu_pages->insert(std::move(mark.node));
    }
    plan->marks.clear();
    plan->writes.assign(b.gpu_writes.begin(), b.gpu_writes.end());
    ASSERT(!s.open_writeback);
    s.open_writeback = plan;
}

/// PERF-GT7-833: a region is about to be taken into another. What the jobs so far wrote goes back out of the old one first: the
/// next job's snapshot, taken from the new one, would have it already, and no comparison after it would find it.
void NativeRenderer::CloseHeldWritebacks() {
    if (Ctx().stream.open_writeback) GlobalBarrier();
    if (!in_async && Ctx().async_stream.open_writeback) {
        SwapAsync(true);
        GlobalBarrier();
        SwapAsync(false);
    }
}

void NativeRenderer::CloseWriteback(Stream& s) {
    const auto plan = std::exchange(s.open_writeback, nullptr);
    if (!plan) return;
    if (!RegionPlanValid(*plan)) { // its region was made anew meanwhile, with what the card wrote in it
        static std::atomic<u32> logged{};
        if (Sample(logged)) LOG_WARNING(Render_Vulkan, "PERF-GT7-833: a held write-back is dropped, its region changed");
        return;
    }
    Native::ReserveAdditional(s.writeback_plan_leases, 2);
    Native::ReserveAdditional(s.pooled_snapshots, plan->before.size());
    RecordRegionWriteback(plan);
}

// FIX-SGT-266 (SHADGT_CPU_WRITEBACK=0 off): with host imports refused (Wine/Proton, FIX-SGT-254) the
// GPU cannot write a region's results back to guest memory, so they were dropped and GT7 raced on a
// black track. The results are copied to readback memory instead, and the CPU writes them to guest
// memory once the GPU is done, queued ahead of any fence deferred after the work.
bool NativeRenderer::CpuWriteback() const {
    static const bool enabled = [] {
        const char* env = std::getenv("SHADGT_CPU_WRITEBACK");
        return !(env && env[0] == '0');
    }();
    const auto* direct = r.buffer_cache.GetDirectMemory();
    return enabled && direct && direct->ImportsRefused();
}

void NativeRenderer::RecordCpuWriteback(WritebackPlan& plan) {
    u64 total = 0;
    for (const auto& part : plan.parts) {
        if (!part.guest) total += part.size * (plan.shader ? 2 : 1);
    }
    if (!total) return;
    CpuWritebackBatch batch;
    const u64 class_size = std::max<u64>(std::bit_ceil(total), 64_KB);
    {
        std::scoped_lock lock{cpu_writeback_mutex};
        const auto found = std::ranges::find_if(free_readbacks, [&](const auto& buffer) {
            return buffer->Size() == class_size;
        });
        if (found != free_readbacks.end()) {
            batch.buffer = std::move(*found);
            free_readbacks.erase(found);
        }
    }
    if (!batch.buffer) {
        batch.buffer = device->CreateBuffer({.size = class_size,
            .usage = Native::Rhi::BufferUsageStorage | Native::Rhi::BufferUsageTransferDst,
            .memory = Native::Rhi::MemoryKind::Readback, .name = "native cpu write-back"});
    }
    if (!batch.buffer || !batch.buffer->Mapped()) {
        static std::atomic<u32> failed{};
        if (Sample(failed)) LOG_WARNING(Render_Vulkan, "FIX-SGT-266: no readback buffer");
        return;
    }
    Stream& s = Begin();
    const vk::Buffer staging{Handle<VkBuffer_T>(batch.buffer->NativeHandle())};
    auto& gate = Common::GuestMappingWritebackGate();
    u64 offset = 0;
    for (const auto& part : plan.parts) {
        if (part.guest) continue;
        const VAddr address = part.guest_offset;
        SnapshotLease::MarkUnsafe(part.page, 4096, 16);
        NoteGpuWrite(frame, part.page, 4096); // PERF-SGT-247
        DropGathers(part.page, 4096);         // FIX-SGT-282
        if (plan.shader) { // the bytes before the work, then after it
            auto* before = plan.before[part.before_index].recorded_copy;
            s.cmd.copyBuffer(vk::Buffer{Handle<VkBuffer_T>(before->NativeHandle())}, staging,
                             vk::BufferCopy{part.before_offset, offset, part.size});
        }
        const u64 after = offset + (plan.shader ? part.size : 0);
        s.cmd.copyBuffer(vk::Buffer{Handle<VkBuffer_T>(part.region_buffer->NativeHandle())},
                         staging, vk::BufferCopy{part.region_offset, after, part.size});
        batch.items.push_back({address, offset, part.size, plan.shader,
                               gate.Capture(address, part.size)});
        offset = after + part.size;
    }
    const vk::MemoryBarrier2 to_host{
        .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eHost,
        .dstAccessMask = vk::AccessFlagBits2::eHostRead};
    s.cmd.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &to_host});
    s.buffers_written = true;
    ++s.commands;
    std::scoped_lock lock{cpu_writeback_mutex};
    cpu_writebacks.push_back(std::move(batch));
}

void NativeRenderer::QueueCpuWritebacks(u64 tick) {
    std::vector<CpuWritebackBatch> batches;
    {
        std::scoped_lock lock{cpu_writeback_mutex};
        if (cpu_writebacks.empty()) return;
        batches.swap(cpu_writebacks);
    }
    r.scheduler.DeferPriorityOperationAt(tick, [this, batches = std::move(batches)]() mutable {
        for (auto& batch : batches) CompleteCpuWriteback(batch);
    });
}

// Runs on the scheduler's completion thread once the GPU has executed the copies.
void NativeRenderer::CompleteCpuWriteback(CpuWritebackBatch& batch) {
    batch.buffer->Invalidate();
    const u8* const data = batch.buffer->Mapped();
    auto& gate = Common::GuestMappingWritebackGate();
    for (const auto& item : batch.items) {
        const auto write = [&](u64 at, u64 bytes) {
            const VAddr to = item.address + at;
            const u8* const from = data + item.offset + (item.shader ? item.size : 0) + at;
            Core::RytyMemory::PrepareCachedAlias(to, bytes); // before the gate (PERF-GTS-359)
            bool written = true;
            // Skipped when the game has unmapped the memory meanwhile.
            gate.Complete(item.token, [&] {
                written = r.memory->TryWriteBacking(reinterpret_cast<void*>(to), from, bytes);
                if (!written) return;
                // A page the CPU wrote and the region has not taken in yet: the GPU's bytes
                // are not the CPU's, so they must not look changed against its snapshot.
                std::scoped_lock lock{region_dirty_mutex};
                const VAddr page = Common::AlignDown(to, 4096);
                if (const auto it = page_snapshots.find(page); it != page_snapshots.end()) {
                    std::memcpy(it->second->data() + (to - page), from,
                                std::min<u64>(bytes, page + 4096 - to));
                }
            });
            if (!written) {
                static std::atomic<u32> failed{};
                if (Sample(failed)) {
                    LOG_WARNING(Render_Vulkan, "FIX-SGT-266: could not write {:#x}+{:#x}", to,
                                bytes);
                }
            }
        };
        if (!item.shader) { // a fill or a copy: every byte is the GPU's
            write(0, item.size);
            continue;
        }
        // A shader: only the 16-byte pieces it changed, so the CPU's other bytes stay.
        const u8* const before = data + item.offset;
        const u8* const after = before + item.size;
        u64 run = 0;
        bool in_run = false;
        for (u64 at = 0; at <= item.size; at += 16) {
            const bool changed =
                at < item.size && std::memcmp(before + at, after + at, 16) != 0;
            if (changed && !in_run) {
                run = at;
                in_run = true;
            } else if (!changed && in_run) {
                write(run, at - run);
                in_run = false;
            }
        }
    }
    static std::atomic<u32> logged{};
    if (logged.fetch_add(1, std::memory_order_relaxed) == 0) {
        LOG_WARNING(Render_Vulkan, "FIX-SGT-266: GPU results are written back by the CPU");
    }
    std::scoped_lock lock{cpu_writeback_mutex};
    if (free_readbacks.size() < 64) free_readbacks.push_back(std::move(batch.buffer));
}

// PERF-GT7-720: FlushWritebacks copies a picture into the regions over its memory, and every page of it was marked
// to be copied in again from guest memory, the same bytes, at the region's next use. Now the picture is only kept in
// mind until that use (Region::held_downloads): it is copied again just into pages the CPU wrote as well.
NativeRenderer::HeldMode NativeRenderer::HeldDownloads() {
    static const HeldMode mode = [] {
        const char* env = std::getenv("SHADGT_HELD_DOWNLOADS");
        if (!env || !*env) return HeldMode::On; // Kyoto Driving Park: 96 % of the copied pages, 0.4 ms of the card a picture; 1.8 million compared, none differ
        return env[0] == 'c' ? HeldMode::Compare : env[0] == '1' ? HeldMode::On : env[0] == 'n' ? HeldMode::Off : HeldMode::Count;
    }();
    return mode;
}

/// SHADGT_HELD_DOWNLOADS=c: the held pages that are not copied in again (`copied` are) go to the CPU, from the region
/// and from guest memory. Compared once the GPU is done with the list.
void NativeRenderer::CheckHeldDownloads(const Region& region, std::span<const std::pair<VAddr, VAddr>> held,
                                        std::span<const VAddr> copied) {
    ReadHeldChecks();
    std::vector<std::pair<VAddr, VAddr>> parts;
    {
        std::scoped_lock lock{region_dirty_mutex};
        for (const auto& [from, to] : held) {
            for (VAddr page = Common::AlignDown(from, 4096); page < to; page += 4096) {
                if (std::ranges::binary_search(copied, page)) continue;
                if (page_snapshots.contains(page)) { // the CPU opened it just now
                    ++held_stats.written;
                    continue;
                }
                const VAddr begin = std::max(from, page), end = std::min(to, page + 4096);
                if (!parts.empty() && parts.back().second == begin && end - parts.back().first <= 1_MB) {
                    parts.back().second = end;
                } else {
                    parts.emplace_back(begin, end);
                }
            }
        }
    }
    auto* direct = r.buffer_cache.GetDirectMemory();
    struct Copy {
        HeldCheck check;
        std::vector<VideoCore::DirectMemory::LeasedPart> guest;
    };
    std::vector<Copy> copies;
    u64 waiting = 0; // bytes: no more than 64 MB at a time
    for (const auto& check : held_checks) waiting += check.size;
    for (const auto& [from, to] : parts) {
        const u64 bytes = to - from;
        const u64 room = std::max<u64>(std::bit_ceil(bytes * 2), 64_KB);
        std::unique_ptr<Native::Rhi::Buffer> buffer;
        if (direct && !in_async && held_checks.size() < 512 && waiting + bytes <= 64_MB &&
            direct->EnsureImported(from, bytes)) {
            if (auto guest = direct->PlanLeasedParts(from, bytes, 4, 4)) {
                const auto kept = std::ranges::find_if(held_check_buffers, [&](const auto& b) { return b->Size() == room; });
                if (kept != held_check_buffers.end()) {
                    buffer = std::move(*kept);
                    held_check_buffers.erase(kept);
                } else {
                    buffer = device->CreateBuffer({.size = room,
                        .usage = Native::Rhi::BufferUsageStorage | Native::Rhi::BufferUsageTransferDst,
                        .memory = Native::Rhi::MemoryKind::Readback, .name = "held download check"});
                }
                if (buffer && buffer->Mapped()) {
                    HeldCheck check;
                    check.buffer = std::move(buffer);
                    check.frame = frame;
                    check.address = from;
                    check.size = bytes;
                    waiting += bytes;
                    copies.push_back({std::move(check), std::move(*guest)});
                    continue;
                }
            }
        }
        held_stats.unread += (Common::AlignUp(to, 4096) - Common::AlignDown(from, 4096)) / 4096;
    }
    if (copies.empty()) return;
    Stream& s = Begin();
    GlobalBarrier();
    for (auto& [check, guest] : copies) {
        const vk::Buffer to{Handle<VkBuffer_T>(check.buffer->NativeHandle())};
        s.cmd.copyBuffer(vk::Buffer{Handle<VkBuffer_T>(region.buffer->NativeHandle())}, to,
                         vk::BufferCopy{.srcOffset = check.address - region.begin, .dstOffset = 0, .size = check.size});
        for (auto& part : guest) {
            s.cmd.copyBuffer(part.buffer, to,
                             vk::BufferCopy{.srcOffset = part.view_offset,
                                            .dstOffset = check.size + part.range_offset,
                                            .size = part.size});
            s.imported_view_leases.push_back(part.lease);
        }
        check.tick = r.scheduler.CurrentTick() + 1;
        held_checks.push_back(std::move(check));
    }
    s.list->Barrier(Native::Rhi::ScopeTransfer, Native::Rhi::ScopeHost);
    GlobalBarrier();
}

void NativeRenderer::NoteHeldWrite(VAddr begin, VAddr end) {
    for (auto& check : held_checks) {
        const VAddr from = std::max(begin, check.address), to = std::min(end, check.address + check.size);
        for (VAddr page = Common::AlignDown(from, 4096); from < to && page < to; page += 4096) {
            check.written.push_back(page);
        }
    }
}

void NativeRenderer::ReadHeldChecks() {
    const u64 done = r.scheduler.GetWorkSemaphore()->KnownGpuTick();
    for (auto it = held_checks.begin(); it != held_checks.end();) {
        if (it->tick > done) {
            ++it;
            continue;
        }
        it->buffer->Invalidate();
        const u8* const own = it->buffer->Mapped();
        const u8* const guest = own + it->size;
        for (VAddr page = Common::AlignDown(it->address, 4096); page < it->address + it->size; page += 4096) {
            const u64 from = std::max(page, it->address) - it->address;
            const u64 to = std::min(page + 4096, it->address + it->size) - it->address;
            const bool same = std::memcmp(own + from, guest + from, to - from) == 0;
            bool written = std::ranges::find(it->written, page) != it->written.end();
            if (!same && !written) { // a write not sorted to its region yet has its copy of the page here
                std::scoped_lock lock{region_dirty_mutex};
                written = page_snapshots.contains(page);
            }
            if (written) {
                ++held_stats.written;
                continue;
            }
            if (same) {
                ++held_stats.same;
                continue;
            }
            if (++held_stats.differ > 100) continue;
            u64 at = from;
            while (own[at] == guest[at]) ++at;
            at &= ~u64{3};
            u32 region_word = 0, guest_word = 0;
            std::memcpy(&region_word, own + at, 4);
            std::memcpy(&guest_word, guest + at, 4);
            HeldPicture picture;
            for (u64 back = 0; back < std::min<u64>(held_picture_count, held_pictures.size()); ++back) {
                const auto& known = held_pictures[(held_picture_count - 1 - back) % held_pictures.size()];
                if (known.frame <= it->frame && it->address + at >= known.address &&
                    it->address + at < known.address + known.size) {
                    picture = known;
                    break;
                }
            }
            LOG_WARNING(Render_Vulkan,
                        "PERF-GT7-720: frame {}: page {:#x} DIFFERS from {:#x} on: region {:08x}, memory {:08x}; "
                        "picture {:#x}+{:#x} {}x{} of frame {}",
                        it->frame, page, it->address + at, region_word, guest_word, picture.address,
                        picture.size, picture.width, picture.height, picture.frame);
        }
        if (held_check_buffers.size() < 32) held_check_buffers.push_back(std::move(it->buffer));
        it = held_checks.erase(it);
    }
}

void NativeRenderer::ReportHeldDownloads() {
    const HeldStats& h = held_stats;
    if (h.report_at != 0) {
        LOG_WARNING(Render_Vulkan,
                    "PERF-GT7-720: {} frames: {} pages copied into regions, {} of them only for a picture; held: {} "
                    "pages left out, {} copied again, {} pictures late; compared: {} same, {} written meanwhile, "
                    "{} not looked at, {} DIFFERENT since the start",
                    frame - h.since, h.pages, h.pictures, h.left_out, h.again, h.late, h.same, h.written,
                    h.unread, h.differ);
    }
    const u64 differ = h.differ;
    held_stats = {};
    held_stats.since = frame;
    held_stats.report_at = frame + 900;
    held_stats.differ = differ;
}

// PERF-SGT-473: about 0.6 ms of the recorder's frame in GT7's Tokyo cockpit replay, for dispatches
// mostly, and less than a third of it copying. Now its lists are kept from one call to the next; a page is
// looked up only in tables that hold something, and once in each; imports are planned and kept only for
// pages copied from them; and a page is read, compared and copied in one go, one page of the CPU's
// cache for all, with only the bytes the GPU copies written to upload memory. SHADGT_LEAN=0: as before.
void NativeRenderer::RefreshRegion(Region& region, VAddr address, u64 size) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::RefreshRegion}; // DIAG-SGT-023
    SortRegionWrites();
    const HeldMode held_mode = HeldDownloads(); // PERF-GT7-720
    if (held_mode != HeldMode::Off && frame >= held_stats.report_at) ReportHeldDownloads();
    auto& dirty = region.dirty_pages;
    if ((dirty.empty() && region.held_downloads.empty()) || size == 0) {
        return;
    }
    const auto sort_pages = [&] {
        if (region.dirty_sorted) return;
        // PERF-GT7-717: the pages nobody asked for yet are sorted already; only what came since is.
        const auto fresh = std::ranges::is_sorted_until(dirty);
        if (fresh != dirty.end()) {
            std::sort(fresh, dirty.end());
            static thread_local std::vector<VAddr> merged;
            merged.resize(dirty.size());
            std::merge(dirty.begin(), fresh, fresh, dirty.end(), merged.begin());
            std::ranges::copy(merged, dirty.begin());
        }
        dirty.erase(std::unique(dirty.begin(), dirty.end()), dirty.end());
        region.dirty_sorted = true;
    };
    sort_pages();
    // Regions survive scene changes and may hold unrelated allocations. Refresh only the
    // pages this operation uses; the rest stay pending, with their original CPU snapshots,
    // until a later operation uses them. GPU-written bytes still come from the region.
    const VAddr begin = Common::AlignDown(std::max(address, region.begin), 4096);
    const VAddr end = std::min(region.end, address + size);
    auto first = std::lower_bound(dirty.begin(), dirty.end(), begin);
    auto last = std::lower_bound(first, dirty.end(), end);
    if (first != last && held_mode >= HeldMode::On && !writebacks.empty() && !in_async) {
        // PERF-GT7-720: the pictures still waiting go back before the CPU's bytes are copied in. The barrier below
        // would send them, and the CPU's bytes would land over them for good.
        Begin();
        GlobalBarrier();
        SortRegionWrites();
        sort_pages();
        first = std::lower_bound(dirty.begin(), dirty.end(), begin);
        last = std::lower_bound(first, dirty.end(), end);
    }
    const bool nothing_dirty = first == last;
    if (!region.held_downloads.empty()) { // PERF-GT7-720
        boost::container::small_vector<std::pair<VAddr, VAddr>, 8> held;
        u64 held_pages = 0, again = 0;
        Native::TakePageDownloadRanges(region.held_downloads, begin, Common::AlignUp(end, 4096),
                                       [&](VAddr from, VAddr to) {
                                           held.emplace_back(from, to);
                                           held_pages += (Common::AlignUp(to, 4096) - Common::AlignDown(from, 4096)) / 4096;
                                       });
        if (!held.empty() && !nothing_dirty) {
            // The CPU wrote these pages too: its bytes first, the picture over them, as for every page before.
            std::scoped_lock lock{region_dirty_mutex};
            for (const auto& [from, to] : held) {
                for (auto page = std::lower_bound(first, last, Common::AlignDown(from, 4096)); page != last && *page < to;
                     ++page) {
                    Native::AddPageDownloadRange(downloaded_ranges[*page], std::max(from, *page),
                                                 std::min(to, *page + 4096));
                    ++again;
                }
            }
        }
        held_stats.again += again;
        held_stats.left_out += held_pages - again;
        if (held_mode == HeldMode::Compare && !held.empty()) {
            CheckHeldDownloads(region, {held.data(), held.size()},
                               {dirty.data() + (first - dirty.begin()), size_t(last - first)});
        }
    }
    if (nothing_dirty) {
        return;
    }
    LeanTimer lean_timer{&Native::DrawTicks::refreshes, Native::MemoLeanRefreshTicks}; // PERF-SGT-472
    auto* direct = r.buffer_cache.GetDirectMemory();
    const bool lean = Common::LeanOn() && direct && !direct->ImportsRefused(); // (refused: as before)
    static thread_local RefreshScratch kept_scratch;
    static thread_local u32 refresh_depth = 0;
    RefreshScratch own_scratch; // (a call within a call, none is known, takes this one)
    RefreshScratch& scratch = lean && refresh_depth == 0 ? kept_scratch : own_scratch;
    ++refresh_depth;
    SCOPE_EXIT {
        --refresh_depth;
        scratch.Clear();
    };
    auto& pages = scratch.pages;
    pages.assign(first, last);
    // By place: Begin and the barrier below may note more pages behind these.
    const size_t first_dirty = size_t(first - dirty.begin());
    Native::MemoCount(Native::MemoLeanRefreshes);
    Native::MemoCount(Native::MemoLeanRefreshPages, pages.size());
    RytyVr::Events::Note(in_async ? "region refreshed by compute" : "region refreshed", pages.front(), pages.size());
    NoteRegionCopy(pages.front(), pages.back() + 4096); // FEAT-GT7-300
#if !defined(NDEBUG)
    const auto refresh_start = std::chrono::steady_clock::now();
    struct Timed {
        std::chrono::steady_clock::time_point start;
        u64& total;
        ~Timed() {
            total += std::chrono::duration_cast<std::chrono::nanoseconds>(
                         std::chrono::steady_clock::now() - start)
                         .count();
        }
    } timed{refresh_start, stats.region_refresh_ns};
    NATIVE_DIAGNOSTIC(stats.region_refresh_pages += pages.size());
    {
        auto& by = diag_region_refresh[region.begin]; // DIAG-GTS-411
        by.end = region.end;
        by.pages += pages.size();
        ++by.refreshes;
    }

#endif
    if (!direct) {
        UNREACHABLE_MSG("native region refresh requires imported guest memory");
        return;
    }
    static const bool reuse_full_download = [] {
        const char* env = std::getenv("SHADGT_REUSE_FULL_DOWNLOAD"); // PERF-SGT-221
        const bool enabled = !(env && std::strcmp(env, "0") == 0);
        return enabled;
    }();
    auto& refresh = scratch.plans;
    if (refresh.size() < pages.size()) refresh.resize(pages.size());
    {
        std::scoped_lock lock{region_dirty_mutex};
        const bool look_remapped = !lean || !remapped_pages.empty();
        const bool look_downloads = !lean || !downloaded_ranges.empty();
        for (size_t i = 0; i < pages.size() && (look_remapped || look_downloads); ++i) {
            if (look_remapped) refresh[i].remapped = remapped_pages.contains(pages[i]);
            if (!look_downloads) continue;
            if (auto it = downloaded_ranges.find(pages[i]); it != downloaded_ranges.end())
                refresh[i].downloads = it->second;
        }
    }
    // FIX-SGT-254 (RyGT #148): with imports refused (Wine/Proton), no page is copied from an
    // import: every page comes from the CPU's copy of guest memory, a remapped one whole. No
    // shader wrote guest memory in place then, so the CPU copy holds what the import would.
    const bool no_imports = direct->ImportsRefused();
    size_t lease_count = 0;
    for (size_t i = 0; i < pages.size(); ++i) {
        const VAddr page = pages[i];
        if (page < region.begin || page >= region.end) {
            UNREACHABLE_MSG("native region refresh page outside region");
            return;
        }
        const u64 page_bytes = std::min<u64>(4096, region.end - page);
        auto& plan = refresh[i];
        if (no_imports && (page - region.begin) % 4 == 0 && page_bytes % 4 == 0) {
            plan.cpu_whole = true;
            continue;
        }
        if ((page - region.begin) % 4 || page_bytes % 4 ||
            !direct->EnsureImported(page, page_bytes)) {
            UNREACHABLE_MSG("native region refresh page import or alignment failed");
            return;
        }
        plan.download_only = reuse_full_download && !plan.remapped && plan.downloads.size() == 1 &&
                             plan.downloads.front().first == page &&
                             plan.downloads.front().second == page + page_bytes;
        // PERF-SGT-473, PERF-GT7-717: only a remapped page is copied from its import, the others from the upload memory.
        if (plan.remapped) {
            auto whole = direct->PlanLeasedParts(page, page_bytes, 4, 4);
            if (!whole) {
                UNREACHABLE_MSG("native region refresh page preflight failed");
                return;
            }
            plan.whole = std::move(*whole);
            lease_count += plan.whole.size();
        }
        for (const auto [from, to] : refresh[i].downloads) {
            if (from < page || to > page + page_bytes || from >= to ||
                (from - region.begin) % 4 || (to - from) % 4 ||
                !direct->EnsureImported(from, to - from)) {
                UNREACHABLE_MSG("native image download range cannot be copied safely");
                return;
            }
            auto parts = direct->PlanLeasedParts(from, to - from, 4, 4);
            if (!parts) {
                UNREACHABLE_MSG("native image download preflight failed");
                return;
            }
            lease_count += parts->size();
            refresh[i].download_parts.push_back(std::move(*parts));
        }
    }
    Stream& s = Begin();
    try {
        Native::ReserveAdditional(s.imported_view_leases, lease_count);
        for (size_t i = 0; i < pages.size(); ++i) {
            if ((refresh[i].remapped && !refresh[i].cpu_whole) || refresh[i].download_only) continue;
            bool valid = false;
            std::tie(refresh[i].upload, refresh[i].upload_offset, refresh[i].mapped) =
                Allocate(std::min<u64>(4096, region.end - pages[i]), 4, &valid);
            if (!valid) {
                UNREACHABLE_MSG("native region refresh upload allocation failed");
                return;
            }
        }
    } catch (...) {
        UNREACHABLE_MSG("native region refresh allocation failed");
        return;
    }
    // PERF-GTS-390: the pages are read into ordinary memory, compared there and written to the
    // upload memory once. They were read into the upload memory and compared from it, 16 bytes
    // a memcmp call (256 calls a page): upload memory is mapped for writing only, and with
    // SHADGT_NATIVE_UPLOAD_VRAM=1 reading it reads video memory back, uncached. 1.75% of the
    // recorder's CPU time in a race at Tokyo was in those calls, from dispatches alone. The
    // bytes compared and uploaded are the same as before.
    // PERF-SGT-473 (lean): read here to find out, before anything is taken off the lists below, that they can
    // be: one byte of a page tells. Each is read whole only where it is compared and copied, after
    // it is watched again.
    // PERF-GT7-717 (otherwise): they are read once, after they are watched (below); a read before that was thrown away.
    std::unique_ptr<u8[]> cpu_copy;
    if (!lean) cpu_copy = std::make_unique_for_overwrite<u8[]>(pages.size() * 4096);
    alignas(64) std::array<u8, 4096> page_copy;
    for (size_t i = 0; lean && i < pages.size(); ++i) {
        if (refresh[i].remapped) continue; // (lean: no page comes whole from the CPU's copy)
        if (!Core::RytyMemory::GuardedCopy(page_copy.data(), reinterpret_cast<const void*>(pages[i]), 1)) {
            UNREACHABLE_MSG("native region refresh cannot safely read guest page");
            return;
        }
    }
    const vk::Buffer dst{Handle<VkBuffer_T>(region.buffer->NativeHandle())};
    // The selected dirty pages are already sorted and unique. Detach their old snapshots
    // before rearming protection: a write fault after that must save a new snapshot for the
    // next refresh, rather than have its snapshot consumed by this one.
    u64 snapshots_before = 0;
    {
        std::scoped_lock lock{region_dirty_mutex};
        snapshots_before = snapshots_taken.load();
        const bool look_remapped = !lean || !remapped_pages.empty();
        const bool look_downloads = !lean || !downloaded_ranges.empty();
        const bool look_ahead = !lean || !ahead_pages.empty();
        for (size_t i = 0; i < pages.size(); ++i) {
            const auto it = look_downloads ? downloaded_ranges.find(pages[i]) : downloaded_ranges.end();
            if ((look_remapped && remapped_pages.contains(pages[i])) != refresh[i].remapped ||
                (it == downloaded_ranges.end() && !refresh[i].downloads.empty()) ||
                (it != downloaded_ranges.end() && it->second != refresh[i].downloads)) {
                UNREACHABLE_MSG("native image download changed during refresh preflight");
                return;
            }
            refresh[i].listed = it != downloaded_ranges.end();
        }
        for (size_t i = 0; i < pages.size(); ++i) {
            if (const auto it = page_snapshots.find(pages[i]); it != page_snapshots.end()) {
                refresh[i].before = std::move(it.value());
                page_snapshots.erase(it);
            }
            refresh[i].opened_ahead = look_ahead && ahead_pages.erase(pages[i]) != 0;
            if (refresh[i].remapped) remapped_pages.erase(pages[i]);
            if (refresh[i].listed) downloaded_ranges.erase(pages[i]); // (the same as in the plan)
        }
    }
    dirty.erase(dirty.begin() + first_dirty, dirty.begin() + first_dirty + pages.size());
    if (held_mode != HeldMode::Off) { // PERF-GT7-720
        held_stats.pages += pages.size();
        for (size_t i = 0; i < pages.size(); ++i) held_stats.pictures += refresh[i].download_only && !refresh[i].before;
    }
    if (dedup_download_pages) region.recent_downloads = {};
    // PERF-104 (port of shadgt7's switch): consecutive pages are watched again in one call.
    // SHADGT_NATIVE_REFRESH_BATCH=0: each page on its own (diagnosis).
    static const bool watch_batch = [] {
        const char* env = std::getenv("SHADGT_NATIVE_REFRESH_BATCH");
        return !(env && env[0] == '0');
    }();
    for (size_t first = 0; first < pages.size();) {
        size_t last = first + 1;
        while (watch_batch && last < pages.size() && pages[last] == pages[last - 1] + 4096) ++last;
        const VAddr watched_end = std::min(region.end, pages[last - 1] + 4096);
        WatchPages(pages[first], watched_end - pages[first]);
        first = last;
    }
    for (size_t i = 0; !lean && i < pages.size(); ++i) {
        if (refresh[i].remapped && !refresh[i].cpu_whole) continue;
        const u64 bytes = std::min<u64>(4096, region.end - pages[i]);
        if (refresh[i].download_only && !refresh[i].before) { // PERF-GT7-717: a picture covers it, nothing of the CPU's is used
#ifdef RYGT_VR_DEV
            std::memset(cpu_copy.get() + i * 4096, 0xCD, bytes);
#endif
            continue;
        }
        if (!Core::RytyMemory::GuardedCopy(cpu_copy.get() + i * 4096,
                reinterpret_cast<const void*>(pages[i]), bytes)) {
            if (refresh[i].remapped) { // FIX-SGT-254: a remapped page nothing can read: zeros
                std::memset(cpu_copy.get() + i * 4096, 0, bytes);
            } else {
                UNREACHABLE_MSG("native region refresh cannot safely read guest page");
                return;
            }
        }
        if (!refresh[i].download_only)
            std::memcpy(refresh[i].mapped, cpu_copy.get() + i * 4096, bytes); // PERF-GTS-390
    }
    for (size_t i = 0; i < pages.size(); ++i) {
        for (auto& part : refresh[i].whole) s.imported_view_leases.push_back(std::move(part.lease));
        for (auto& group : refresh[i].download_parts)
            for (auto& part : group) s.imported_view_leases.push_back(std::move(part.lease));
    }
    if (held_mode >= HeldMode::On && !in_async && !writebacks.empty()) ++held_stats.late; // PERF-GT7-720
    GlobalBarrier();
    s.buffers_written = true;
    GpuNote(s, [&](std::string& note) { // DIAG-GT7-749
        size_t only = 0;
        for (size_t i = 0; i < pages.size(); ++i) only += refresh[i].download_only;
        note += fmt::format(" pages {:x}: {:x} x{} ({} only the card's)", region.begin, pages.front(), pages.size(), only);
    });
    // One protection operation per contiguous run, instead of one per dirty page. All pages
    // are watched before comparing guest bytes, so writes racing with the comparison still
    // fault and remain pending for the next use.
    const auto copy_imported = [&](VAddr from, const auto& parts) {
        for (const auto& part : parts)
            s.cmd.copyBuffer(part.buffer, dst,
                vk::BufferCopy{.srcOffset = part.view_offset,
                               .dstOffset = from - region.begin + part.range_offset,
                               .size = part.size});
    };
    const u8* now = nullptr; // the page's bytes (PERF-GTS-390: not the upload memory)
    const auto copy_snapshot = [&](size_t index, VAddr from, u64 bytes) {
        if (refresh[index].download_only) {
            return;
        }
        // The CPU can rewrite/reuse the imported guest pages before a queued
        // copy executes. Upload exactly the bytes compared below from storage
        // retained by this stream until GPU completion, not from the live pages.
        const u64 offset = from - pages[index];
#ifdef RYGT_VR_DEV
        CullWatch::Over(from, bytes, now + offset, CullWatch::g_why); // DIAG-GT7-457
#endif
        if (lean) std::memcpy(refresh[index].mapped + offset, now + offset, bytes);
        s.cmd.copyBuffer(refresh[index].upload, dst,
                         vk::BufferCopy{.srcOffset = refresh[index].upload_offset + offset,
                                        .dstOffset = from - region.begin,
                                        .size = bytes});
    };
    // PERF-SGT-446: a page's downloads (the GPU's writes in it) land over its CPU copy, so they
    // wait for that copy. They were copied right after it, behind a barrier per page: ~240
    // barriers a frame in GT7 races (DIAG-GTS-460). A download range lies inside its own
    // page (checked above), so no other page's copy touches it: all pages' CPU copies go first,
    // then one barrier, then all downloads.
    auto& download_pages = scratch.download_pages;
    for (size_t i = 0; i < pages.size(); ++i) {
        const VAddr page = pages[i];
        if (page < region.begin || page >= region.end) {
            continue;
        }
        const auto recent = region.cpu_pages->find(page);
        bool was_recent = recent != region.cpu_pages->end() && frame >= recent->second &&
                          frame - recent->second <= 600;
#ifdef RYGT_VR_DEV
        static const bool never_recent = std::getenv("RYGT_CULL_FORCE") != nullptr; // DIAG-GT7-457: the rare case, often
        if (never_recent) was_recent = false;
#endif
        auto& plan = refresh[i];
        if (recent != region.cpu_pages->end()) plan.cpu_frame = &recent->second;
        const auto note_cpu_write = [&] {
            if (!plan.cpu_frame) plan.cpu_frame = &region.cpu_pages->try_emplace(page).first->second;
            *plan.cpu_frame = frame;
        };
        const bool gpu_wrote = !region.gpu_pages->empty() && region.gpu_pages->erase(page) != 0;
        static const bool compare_all = [] {
            const char* env = std::getenv("SHADGT_NATIVE_REGION_COMPARE");
            return env && env[0] == '1';
        }();
        static const bool force_whole = [] {
            const char* env = std::getenv("SHADGT_NATIVE_REGION_WHOLE");
            return env && env[0] == '1';
        }();
        const u64 page_bytes = std::min<u64>(4096, region.end - page);
        const auto& before = plan.before;
        if (!plan.remapped && !plan.opened_ahead && (plan.downloads.empty() || before))
            note_cpu_write();
        const auto copy_downloads = [&] {
            if (plan.downloads.empty() || plan.cpu_whole) return; // FIX-SGT-254: none planned
            download_pages.push_back(i); // PERF-SGT-446: copied after the loop
        };
        if (plan.remapped && !plan.cpu_whole) { copy_imported(page, plan.whole); copy_downloads(); continue; }
        if (!plan.remapped && plan.opened_ahead && !was_recent && !before) { copy_downloads(); continue; }
        if (!lean) {
            now = cpu_copy.get() + i * 4096;
        } else {
            now = page_copy.data();
            if (!Core::RytyMemory::GuardedCopy(page_copy.data(), reinterpret_cast<const void*>(page),
                                               page_bytes)) {
                UNREACHABLE_MSG("native region refresh cannot safely read guest page");
                return;
            }
            // A write since the page was watched again may be in these bytes already, and left a copy
            // of the page from before it. The next refresh compares with that copy: it has to be what
            // the region gets here, or a value written and put back stays in the region.
            if (snapshots_taken.load() != snapshots_before && plan.downloads.empty()) {
                std::scoped_lock lock{region_dirty_mutex};
                if (const auto it = page_snapshots.find(page); it != page_snapshots.end() && it->second) {
                    std::memcpy(it->second->data(), page_copy.data(), page_bytes);
                }
            }
        }
        if (plan.remapped) { copy_snapshot(i, page, page_bytes); continue; }
        static const bool keep_card_writes = [] { // FIX-GT7-458
            const char* env = std::getenv("SHADGT_KEEP_CARD_WRITES");
            return env ? env[0] != '0' : Common::IsGt7();
        }();
        if (keep_card_writes && !force_whole && page_bytes % 4 == 0 && CardWrites::MayTouch(page, frame)) {
            const bool changed_only = !NativeRegionWritebackEnabled() || plan.opened_ahead ||
                                      (was_recent && (gpu_wrote || compare_all));
#ifdef RYGT_VR_DEV
            CullWatch::g_why = "FIX-GT7-458";
#endif
            if (!before) {
                ++CardWrites::g_unknown;
            } else if (CardWrites::CopyAround(page, page_bytes, frame, now, before->data(), changed_only,
                                              [&](u64 at, u64 bytes) { copy_snapshot(i, page + at, bytes); })) {
                if (std::memcmp(now, before->data(), page_bytes) != 0) note_cpu_write();
                copy_downloads();
                continue;
            }
        }
        if (force_whole || !before || (NativeRegionWritebackEnabled() && !plan.opened_ahead &&
                                      (!was_recent || (!gpu_wrote && !compare_all)))) {
#ifdef RYGT_VR_DEV
            CullWatch::g_why = !before ? "whole, no copy of before" : !was_recent ? "whole, page not written lately" : "whole, no write of the card noted";
#endif
            copy_snapshot(i, page, page_bytes);
            copy_downloads();
            continue;
        }
#ifdef RYGT_VR_DEV
        CullWatch::g_why = "part";
#endif
        // The runs of 16-byte pieces the CPU changed (gaps under 64 bytes joined).
        constexpr u64 Piece = 16;
        u64 run_begin = 0, run_end = 0, changed = 0;
        bool in_run = false;
        // PERF-GTS-390: a page that did not change is found with one compare; a whole piece is
        // compared as two 64-bit words, not with a memcmp call. The runs found are the same.
        const bool page_same = std::memcmp(now, before->data(), page_bytes) == 0;
        const auto piece_same = [&](u64 at, u64 n) {
            if (n != Piece) {
                return std::memcmp(now + at, before->data() + at, n) == 0;
            }
            std::array<u64, 2> a, b;
            std::memcpy(a.data(), now + at, Piece);
            std::memcpy(b.data(), before->data() + at, Piece);
            return ((a[0] ^ b[0]) | (a[1] ^ b[1])) == 0;
        };
        for (u64 at = 0; !page_same && at < page_bytes; at += Piece) {
            const u64 n = std::min(Piece, page_bytes - at);
            if (piece_same(at, n)) {
                continue;
            }
            if (in_run && at - run_end < 64) {
                run_end = at + n;
                continue;
            }
            if (in_run) {
                copy_snapshot(i, page + run_begin, run_end - run_begin);
                changed += run_end - run_begin;
            }
            in_run = true;
            run_begin = at;
            run_end = at + n;
        }
        if (in_run) {
            copy_snapshot(i, page + run_begin, run_end - run_begin);
            changed += run_end - run_begin;
        }
        if (changed) note_cpu_write();
        copy_downloads();
        NATIVE_DIAGNOSTIC(++stats.region_partial_pages);
        NATIVE_DIAGNOSTIC(stats.region_partial_bytes += changed);
    }
    if (!download_pages.empty()) {
        const vk::MemoryBarrier2 after_cpu_copy{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .dstAccessMask = vk::AccessFlagBits2::eTransferRead | vk::AccessFlagBits2::eTransferWrite};
        s.cmd.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &after_cpu_copy});
        for (const size_t i : download_pages)
            for (size_t n = 0; n < refresh[i].downloads.size(); ++n)
                copy_imported(refresh[i].downloads[n].first, refresh[i].download_parts[n]);
    }
    {
        std::scoped_lock lock{region_dirty_mutex};
        if (cpu_recent_pages.size() >= 1'000'000) cpu_recent_pages.clear();
        for (size_t i = 0; i < pages.size(); ++i) {
            if (refresh[i].cpu_frame) cpu_recent_pages[pages[i]] = *refresh[i].cpu_frame;
        }
    }
    s.buffers_written = true;
    NATIVE_DIAGNOSTIC(++stats.region_refreshes);
#if !defined(NDEBUG)
    if (stats.region_partial_pages != 0 && Sample(logged_partial)) {
        LOG_INFO(Render_Vulkan, "FIX-173: region pages copied in part: {} ({:.1f} KB of {:.1f} KB)",
                 stats.region_partial_pages, stats.region_partial_bytes / 1024.0,
                 stats.region_partial_pages * 4.0);
    }
#endif
}

} // namespace Vulkan
