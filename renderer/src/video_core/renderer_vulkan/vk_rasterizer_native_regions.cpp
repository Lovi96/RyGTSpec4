// REFACTOR-SGT-308: NativeRenderer's regions, mirrors and region writebacks, moved from vk_rasterizer_native.cpp.
#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"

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
    if (S10()) {
        S10Rebuilt(); // FEAT-SGT-079 (S10): the change, as a job-stamped intent
    } else if (region_view) {
        S11Unpublished(); // FEAT-SGT-079 (S11): a change with no intent: views stay off
    }
    MapsChanged(); // FEAT-SGT-079: see MapsReady
}

NativeRenderer::Region* NativeRenderer::RegionOver(VAddr address, u64 size) {
    Region* const found = RegionOverAnswer(address, size);
    if (validate) [[unlikely]] ValNote(0, address, size, found); // FEAT-SGT-079 (free3)
    return found;
}

NativeRenderer::Region* NativeRenderer::RegionOverAnswer(VAddr address, u64 size) {
    MapLookup(); // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1)
    if (region_view) [[unlikely]] { // FEAT-SGT-079 (S11): a recorder in a job reads its view
        if (Region* found; S11Over(address, size, found)) return found;
    }
    Native::LockTime::NoteFreeRead(Native::LockTime::FreeRegionLive); // FEAT-SGT-079 (free3)
    const size_t i = size_t(std::upper_bound(region_begins.begin(), region_begins.end(), address) -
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
} // namespace

NativeRenderer::Region* NativeRenderer::MakeRegion(VAddr address, u64 size, bool write) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::MakeRegion}; // DIAG-SGT-023
    TurnStop turn_stop{*this, 0}; // FEAT-SGT-079: before any lock
    S10EmitScope s10_emit{*this}; // FEAT-SGT-079 (S10): its intents, once the locks are released
    auto* direct = r.buffer_cache.GetDirectMemory();
    // The new region takes in every region it overlaps (their GPU-written contents kept).
    VAddr begin = Common::AlignDown(address, 4096);
    VAddr end = Common::AlignUp(address + size, 4096);
    ChunkGateChange(begin, end); // FEAT-SGT-079: a range made
    if (map_count) { // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1): a make reads the map over its range
        MapScope use{true, MapSetUse, MapMake};
        MapReadStructure(begin, end);
    }
    std::vector<Region> merged;
    static_assert(std::is_nothrow_move_constructible_v<Region>);
    // FEAT-SGT-079 (S12): regions taken in stay whole in their nodes (a lower job's view may
    // still use them); `olds` names the regions taken in either way.
    const bool retire = S12();
    std::vector<RegionNode> kept;
    std::vector<Region*> olds;
    Region region;
    size_t region_count;
    {
        std::shared_lock map_lock{buffer_map_mutex};
        region_count = regions.size();
    }
    merged.reserve(region_count);
    if (retire) kept.reserve(region_count); // FEAT-SGT-079 (S12): the callback must not throw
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
    // FEAT-SGT-079 (S14): over the live map, or the view's extents (a plan from the view).
    const auto takes_listed_in = [&](const auto& map, VAddr from, VAddr to) {
        if (!avoid_listed) return false;
        for (const auto& [listed_begin, listed_end] : NativeInplaceRanges()) {
            if (from >= listed_end || to <= listed_begin) continue;
            if (address < listed_end && address + size > listed_begin) continue; // asked for
            bool held = false;
            for (const auto& [base, other] : map) {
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
    const auto takes_listed = [&](VAddr from, VAddr to) { return takes_listed_in(regions, from, to); };
    const auto make_buffer = [&](VAddr from, VAddr to) {
        return device->CreateBuffer({.size = to - from,
            .usage = Native::Rhi::BufferUsageStorage | Native::Rhi::BufferUsageVertex |
                     Native::Rhi::BufferUsageIndex | Native::Rhi::BufferUsageIndirect |
                     Native::Rhi::BufferUsageTransferSrc | Native::Rhi::BufferUsageTransferDst,
            .memory = Native::Rhi::MemoryKind::DeviceLocal, .name = "native region"});
    };
    // FEAT-SGT-079 (S15): on a recorder in a job, the make carries out the plan made from its
    // view (the same planning, over its extents). The live map is still the one changed: under
    // one hold of the map lock the regions the plan names are checked to be the live nodes (same
    // start, end and Region) with no other live region in the planned range, and those nodes are
    // taken in (the buffer is made before). A check that fails (another job's change in the
    // range; never in turn) drops the buffer and the live plan below is done, counted. One plan
    // in 4 is also compared with the live plan (in turn: the same).
    // FEAT-SGT-079 (free37, SHADGT_RECORDER_B_FREE37_OWN=0: as free36): a read's make that would take in a region a
    // later job made is refused here, the map left as it is: the later region keeps what that job and the ones after
    // it write there (free22's fill could not carry it: the later job's GPU writes replay after this job's copy). The
    // caller binds a buffer of this job's own (Free37Own). Before the buffer is made, so S14 sees no difference; S15's
    // execution of a view plan does not take one in either (its check fails, the live plan below refuses).
    const u64 own_job = AmdGpu::DrawPipe::JobItem() ? 0 : AmdGpu::DrawPipe::JobNumber();
    const bool own_refuse = !write && own_job != 0 && Native::LockTime::Free37OwnOn() && !Ctx().free37_force;
    bool refused_late = false;
    Ctx().free37_refused = false;
    bool s15_done = false;
    if (region_execute) {
        S14Extents view;
        auto from = std::chrono::steady_clock::now();
        u64 ns = 0;
        if (S15Start(S15Make, &view, write)) {
            VAddr plan_begin = begin, plan_end = end;
            bool plan_replace = false;
            Native::ReplaceOverlappingRegions(
                view, plan_begin, plan_end, write, size, 1_GB,
                [&](VAddr lo, VAddr hi) {
                    return direct && hi - lo <= 1_GB && r.IsMappedStart(lo) &&
                           r.memory->IsValidGpuMapping(lo, hi - lo) && !takes_listed_in(view, lo, hi);
                },
                [&](VAddr, VAddr) {
                    plan_replace = true;
                    return false; // the buffer is made below
                },
                [](S14Extent&&) {}, RegionGrowSlack());
            std::vector<S14Extent> plan_taken; // by start, as the view
            if (plan_replace) {
                for (const auto& [base, extent] : view) {
                    if (extent.begin < plan_end && extent.end > plan_begin) plan_taken.push_back(extent);
                }
            }
            ns += S14Since(from);
            if (plan_replace) region.buffer = make_buffer(plan_begin, plan_end);
            from = std::chrono::steady_clock::now();
            const bool compare = S15Sample();
            std::unique_lock map_lock{buffer_map_mutex}; // OPT-010
            if (compare) { // the live plan, planned only
                VAddr live_begin = begin, live_end = end;
                bool live_replace = false;
                Native::ReplaceOverlappingRegions(
                    regions, live_begin, live_end, write, size, 1_GB,
                    [&](VAddr lo, VAddr hi) {
                        return direct && hi - lo <= 1_GB && r.IsMappedStart(lo) &&
                               r.memory->IsValidGpuMapping(lo, hi - lo) && !takes_listed(lo, hi);
                    },
                    [&](VAddr, VAddr) {
                        live_replace = true;
                        return false;
                    },
                    [](Region&&) {}, RegionGrowSlack());
                bool same = live_replace == plan_replace &&
                            (!plan_replace || (live_begin == plan_begin && live_end == plan_end));
                if (same && plan_replace) {
                    size_t k = 0;
                    for (const auto& [base, other] : regions) {
                        if (other.begin < live_end && other.end > live_begin) {
                            same &= k < plan_taken.size() && plan_taken[k].begin == other.begin;
                            ++k;
                        }
                    }
                    same &= k == plan_taken.size();
                }
                S15Note(S15Make, S15Compared);
                if (!same) {
                    S15Note(S15Make, S15Differs); // must be 0
                    static std::atomic<u32> logged{};
                    if (logged.fetch_add(1, std::memory_order_relaxed) < 8) {
                        LOG_WARNING(Render_Vulkan,
                                    "FEAT-SGT-079 S15: a make's plan from the view {:#x}-{:#x} differs "
                                    "from the live plan {:#x}-{:#x}",
                                    plan_begin, plan_end, live_begin, live_end);
                    }
                }
            }
            if (!plan_replace || !region.buffer) {
                // Refused by the plan, or no buffer: as the live make that refuses (nothing taken in).
                S15Note(S15Make, plan_replace ? S15NoBuffer : S15Refused);
                NoteOwnedMapChange(); // PERF-GT7-133
                RebuildRegionIndex(); // PERF-SGT-046
                S15Ns(ns + S14Since(from));
                return nullptr;
            }
            bool named = true;
            size_t live_count = 0;
            auto it = regions.upper_bound(plan_begin);
            if (it != regions.begin() && std::prev(it)->second.end > plan_begin) --it;
            for (; it != regions.end() && it->second.begin < plan_end; ++it) {
                if (it->second.end <= plan_begin) continue;
                const auto at = std::ranges::lower_bound(plan_taken, it->second.begin, {}, &S14Extent::begin);
                named &= at != plan_taken.end() && at->begin == it->second.begin &&
                         at->end == it->second.end && at->ptr == &it->second;
                named &= !(own_refuse && it->second.made_job > own_job); // FEAT-SGT-079 (free37)
                ++live_count;
            }
            named &= live_count == plan_taken.size();
            if (named) {
                region.begin = plan_begin;
                region.end = plan_end;
                for (const auto& extent : plan_taken) {
                    RegionNode node = regions.extract(extent.begin);
                    Native::LockTime::NoteOrdered(Native::LockTime::OrdRegion); // FEAT-SGT-079 (ordered1)
                    Region& old = node.mapped();
                    retired_watch_ranges.emplace_back(old.begin, old.end);
                    ChunkGateChange(old.begin, old.end); // FEAT-SGT-079
                    NoteMapChange(MapRegionTakenIn); // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1)
                    if (retire) {
                        S12Hold(&node.mapped()); // FEAT-SGT-079 (free12): before the rebuild publishes it
                        kept.push_back(std::move(node)); // FEAT-SGT-079 (S12)
                    } else {
                        merged.push_back(std::move(old));
                    }
                    ++regions_taken_in;
                }
                NoteOwnedMapChange(); // PERF-GT7-133: regions were taken out
                RebuildRegionIndex(); // PERF-SGT-046
                begin = plan_begin;
                end = plan_end;
                S15Note(S15Make, S15Executed);
                s15_done = true;
            } else {
                S15Note(S15Make, S15CheckFailed); // must be 0 in turn: the live plan below
                region.buffer.reset();
                static std::atomic<u32> logged{};
                if (logged.fetch_add(1, std::memory_order_relaxed) < 8) {
                    LOG_WARNING(Render_Vulkan,
                                "FEAT-SGT-079 S15: a make {:#x}-{:#x} from the view does not match "
                                "the live map there; the live plan is done",
                                plan_begin, plan_end);
                }
            }
            ns += S14Since(from);
        }
        S15Ns(ns);
    }
    if (!s15_done) { // FEAT-SGT-079 (S15): the live plan, as before
    // FEAT-SGT-079 (S14): on a recorder in a job (sampled), the make planned from the view as
    // well (the same planning, over its extents; nothing made or taken in) and compared with the
    // live plan below, which is the one done (in turn: the same). At S15 S15's comparison does it.
    S14Extents s14_view;
    const auto s14_from = region_writers ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const bool s14_plan = region_writers && !region_execute && S14ViewExtents(s14_view, S14Make);
    VAddr s14_begin = begin, s14_end = end;
    bool s14_replace = false, live_replace = false;
    std::vector<VAddr> s14_taken, live_taken;
    u64 s14_ns = 0;
    if (s14_plan) {
        Native::ReplaceOverlappingRegions(
            s14_view, s14_begin, s14_end, write, size, 1_GB,
            [&](VAddr from, VAddr to) {
                return direct && to - from <= 1_GB && r.IsMappedStart(from) &&
                       r.memory->IsValidGpuMapping(from, to - from) &&
                       !takes_listed_in(s14_view, from, to);
            },
            [&](VAddr, VAddr) {
                s14_replace = true;
                return false; // planned only
            },
            [](S14Extent&&) {}, RegionGrowSlack());
        if (s14_replace) {
            for (const auto& [base, extent] : s14_view) {
                if (extent.begin < s14_end && extent.end > s14_begin) s14_taken.push_back(extent.begin);
            }
        }
        s14_ns = S14Since(s14_from);
    }
    {
        std::unique_lock map_lock{buffer_map_mutex}; // OPT-010
        const auto action = Native::ReplaceOverlappingRegions(
            regions, begin, end, write, size, 1_GB,
            [&](VAddr from, VAddr to) {
                return direct && to - from <= 1_GB && r.IsMappedStart(from) &&
                       r.memory->IsValidGpuMapping(from, to - from) &&
                       !takes_listed(from, to); // FIX-SGT-012
            }, [&](VAddr from, VAddr to) {
            live_replace = true; // FEAT-SGT-079 (S14)
            if (own_refuse) { // FEAT-SGT-079 (free37)
                auto at = regions.upper_bound(from);
                if (at != regions.begin()) --at;
                for (; at != regions.end() && at->second.begin < to; ++at) {
                    if (at->second.end > from && at->second.made_job > own_job) {
                        refused_late = true;
                        return false;
                    }
                }
            }
            region.begin = from;
            region.end = to;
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
        }, [&](RegionNode&& node) {
                Region& old = node.mapped();
                retired_watch_ranges.emplace_back(old.begin, old.end);
                ChunkGateChange(old.begin, old.end); // FEAT-SGT-079
                NoteMapChange(MapRegionTakenIn); // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1)
                if (retire) {
                    S12Hold(&node.mapped()); // FEAT-SGT-079 (free12): before the rebuild publishes it
                    kept.push_back(std::move(node)); // FEAT-SGT-079 (S12): the node stays where it is
                } else {
                    merged.push_back(std::move(old));
                }
                ++regions_taken_in;
                if (s14_plan) live_taken.push_back(old.begin); // FEAT-SGT-079 (S14)
        }, RegionGrowSlack());
        if (s14_plan) { // FEAT-SGT-079 (S14)
            // A buffer not made (the live make refused after planning) is not a difference.
            const bool not_made = live_replace && !region.buffer;
            S14Planned(S14Make, not_made || (s14_replace == live_replace && s14_taken == live_taken &&
                                             (!live_replace || (s14_begin == begin && s14_end == end))),
                       begin, end, s14_ns);
        }
        NoteOwnedMapChange(); // PERF-GT7-133: regions may have been taken out
        RebuildRegionIndex(); // PERF-SGT-046
        if (action == Native::RegionMergeDisposition::Preserve) {
            if (!kept.empty()) S12Unhold(kept); // FEAT-SGT-079 (free12): not retired here
            Ctx().free37_refused = refused_late; // FEAT-SGT-079 (free37)
            return nullptr;
        }
    }
    } // FEAT-SGT-079 (S15)
    olds.reserve(merged.size() + kept.size());
    for (auto& old : merged) olds.push_back(&old);
    for (auto& node : kept) olds.push_back(&node.mapped()); // FEAT-SGT-079 (S12)
    const OpenMapChange map_change{*this}; // FEAT-SGT-079: the region is in the maps at the end only
    StampBuffers(begin, end); // FEAT-SGT-084
    Native::MemoCountNow(Native::MemoMoveRegion);
    buffer_log.Note(begin, end); // OPT-010
    std::atomic_thread_fence(std::memory_order_release); // FEAT-SGT-079 (free45): the log before the generation
    ++buffer_generation; // OPT-003: regions are taken in or made
    // DIAG-SGT-013: a region that covers part of a listed in-place range, and what asked for it.
    static std::atomic<u32> listed_regions_logged{0};
    if (listed_regions_logged.load(std::memory_order_relaxed) < 24 &&
        std::ranges::any_of(NativeInplaceRanges(), [&](const auto& range) {
            return begin < range.second && end > range.first;
        }) && listed_regions_logged.fetch_add(1, std::memory_order_relaxed) < 24) {
        LOG_WARNING(Render_Vulkan,
                    "DIAG-SGT-013: region {:#x}-{:#x} over a listed in-place range; asked {:#x}+{:#x} "
                    "({}), {} regions taken in, frame {}",
                    begin, end, address, size, write ? "write" : "read", olds.size(), frame);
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
    // FEAT-SGT-079 (free22): a region taken in that a higher job made (two recorders: the higher job's make came
    // first in arrival order) is filled by that job's list, which replays after this one: its buffer is empty
    // when this make's copy runs, and the new region kept that emptiness for good (GT7: whole vertex buffers
    // read as zeros at FREE=3 with mirrors off; the "free10: ... took out the extent that the higher job made"
    // line). Its range is filled as of this make's job instead: from guest memory (a gap, below), then from the
    // regions that job's make took in (kept whole by S12 until every lower job is recorded, this one too),
    // which hold what lower jobs' GPU work wrote there. Their own copies are in lists that replay before this
    // one. What jobs at or above the higher one wrote into its region is not carried (not repairable here).
    const u64 make_job = AmdGpu::DrawPipe::JobItem() ? 0 : AmdGpu::DrawPipe::JobNumber();
    const auto late = [&](const Region* old) { return make_job != 0 && old->made_job > make_job; };
    std::vector<const Region*> late_sources;
    std::vector<Native::RegionInitRange> covered;
    covered.reserve(olds.size());
    for (const Region* old : olds) {
        if (!late(old)) {
            covered.push_back({old->begin,old->end});
            continue;
        }
        late_takeins[0].fetch_add(1, std::memory_order_relaxed);
        if (Native::LockTime::Timed()) { // FEAT-SGT-079 (free36): counting only
            region.late_job = std::max(region.late_job, old->made_job); // FEAT-SGT-079 (free35)
            free36_counts[write ? 1 : 0].fetch_add(1, std::memory_order_relaxed);
        }
        const size_t had = late_sources.size();
        S12KeptOf(old->made_job, old->begin, old->end, late_sources);
        static std::atomic<u32> logged{};
        if (logged.fetch_add(1, std::memory_order_relaxed) < 8) {
            LOG_WARNING(Render_Vulkan,
                        "FEAT-SGT-079 free22: the make {:#x}-{:#x} ({} {:#x}+{:#x}) of job {} took in {:#x}-{:#x}, made by "
                        "the higher job {} (filled by its list later): filled from guest memory and {} region(s) that job took in",
                        begin, end, write ? "write" : "read", address, size, make_job, old->begin, old->end,
                        old->made_job, late_sources.size() - had);
        }
    }
    std::erase_if(late_sources, [&](const Region* source) {
        const bool too_late = late(source); // made by a higher job as well: guest memory stays there
        late_takeins[too_late ? 2 : 1].fetch_add(1, std::memory_order_relaxed);
        return too_late || source->end <= begin || source->begin >= end;
    });
    const auto gaps = Native::RegionInitGaps(begin,end,covered);
    u64 guest_init_bytes = 0;
    for (const auto gap : gaps) guest_init_bytes += gap.end-gap.begin;
    GateNote(GateSite::MakeRegion); // FEAT-SGT-079
    Stream& s = Begin();
    GlobalBarrier();
    const vk::Buffer dst{Handle<VkBuffer_T>(region.buffer->NativeHandle())};
    // Initialize only uncovered guest spans. The covered bytes come from the
    // authoritative old GPU buffers below, including their pending CPU dirty pages.
    // FEAT-SGT-079 (free36): one guest range copied in, as the gaps are (also used after free22's late sources).
    const auto copy_guest = [&](Native::RegionInitRange gap) {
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
    };
    for (const auto gap : gaps) copy_guest(gap);
    // Retain the existing transfer dependency before restoring authoritative data.
    // Planned guest gaps and old GPU ranges are disjoint.
    if (!olds.empty()) {
        s.list->Barrier(Native::Rhi::ScopeTransfer, Native::Rhi::ScopeTransfer);
    }
    for (const Region* source : late_sources) { // FEAT-SGT-079 (free22): over the guest bytes of its range
        const VAddr from = std::max(source->begin, begin), to = std::min(source->end, end);
        s.cmd.copyBuffer(vk::Buffer{Handle<VkBuffer_T>(source->buffer->NativeHandle())}, dst,
                         vk::BufferCopy{.srcOffset = from - source->begin, .dstOffset = from - begin, .size = to - from});
    }
    // FEAT-SGT-079 (free36, SHADGT_RECORDER_B_FREE36=0: as free35): the pages of those sources the CPU wrote that the
    // higher job's region took since its make (its refresh copied guest memory into its own buffer: the source kept the
    // bytes from before; taken_since_make, any copy kind) or that were due in the source are copied from guest memory over them, as the gaps are. The source's
    // buffer never saw those CPU writes, and the higher region's books no longer had them due, so the new region kept
    // the old bytes with nothing due until the CPU wrote the pages again (GT7: the ghost car's vertices wrong after
    // its first load, right after the second). What the higher job's GPU work wrote into its region is still not
    // carried.
    if (!late_sources.empty() && Native::LockTime::Free36On()) {
        std::vector<VAddr> taken_pages;
        const bool timed = Native::LockTime::Timed();
        u64 gpu_written = 0;
        {
            std::scoped_lock books{write_books_mutex};
            for (const Region* old : olds) {
                if (!late(old)) continue;
                for (const Region* source : late_sources) {
                    const VAddr from = std::max({source->begin, old->begin, begin});
                    const VAddr to = std::min({source->end, old->end, end});
                    if (from >= to) continue;
                    const auto take = [&](VAddr page) {
                        if (page + 4096 <= from || page >= to) return;
                        taken_pages.push_back(page);
                        if (timed && (old->gpu_pages->contains(page) || source->gpu_pages->contains(page))) {
                            ++gpu_written; // the whole-page copy may overwrite what GPU work wrote there
                        }
                    };
                    for (const VAddr page : source->dirty_pages) take(page);
                    if (old->taken_since_make) {
                        for (const VAddr page : *old->taken_since_make) take(page);
                    }
                }
            }
        }
        std::ranges::sort(taken_pages);
        taken_pages.erase(std::unique(taken_pages.begin(), taken_pages.end()), taken_pages.end());
        if (!taken_pages.empty()) {
            s.list->Barrier(Native::Rhi::ScopeTransfer, Native::Rhi::ScopeTransfer); // over the source copies
            u64 runs = 0;
            for (size_t i = 0; i < taken_pages.size();) {
                size_t j = i + 1;
                while (j < taken_pages.size() && taken_pages[j] == taken_pages[j - 1] + 4096) ++j;
                const VAddr from = std::max(taken_pages[i], begin);
                const VAddr to = std::min(taken_pages[j - 1] + 4096, end);
                if (from < to) {
                    copy_guest({from, to});
                    ++runs;
                }
                i = j;
            }
            if (Native::LockTime::Timed()) {
                free36_counts[2].fetch_add(1, std::memory_order_relaxed);
                free36_counts[3].fetch_add(taken_pages.size(), std::memory_order_relaxed);
                free36_counts[4].fetch_add(runs, std::memory_order_relaxed);
                free36_counts[6].fetch_add(gpu_written, std::memory_order_relaxed);
            }
        } else if (Native::LockTime::Timed()) {
            free36_counts[5].fetch_add(1, std::memory_order_relaxed);
        }
    }
    for (Region* const old_ptr : olds) {
        Region& old = *old_ptr;
        if (!late(&old)) // FEAT-SGT-079 (free22): a higher job's region: filled above instead
        s.cmd.copyBuffer(vk::Buffer{Handle<VkBuffer_T>(old.buffer->NativeHandle())}, dst,
                         vk::BufferCopy{.srcOffset = 0,
                                        .dstOffset = old.begin - begin,
                                        .size = old.end - old.begin});
        // FEAT-SGT-079 (S12): a kept region keeps its buffer (freed with it by the sequencer).
        if (!retire) s.keep.push_back(std::move(old.buffer)); // freed once the list ran
        // FIX-173: CPU writes to it not copied in yet are copied in at the new one's next use.
        std::scoped_lock books{write_books_mutex}; // FEAT-SGT-079
        region.dirty_pages.insert(region.dirty_pages.end(), old.dirty_pages.begin(),
                                  old.dirty_pages.end());
        if (retire) { // FEAT-SGT-079 (S12): copied, so a kept region keeps its books
            region.cpu_pages->insert(old.cpu_pages->begin(), old.cpu_pages->end());
            region.gpu_pages->insert(old.gpu_pages->begin(), old.gpu_pages->end());
        } else {
            region.cpu_pages->merge(*old.cpu_pages);
            region.gpu_pages->merge(*old.gpu_pages);
        }
        region.dirty_sorted = false;
        region.dirty_any.Set(!region.dirty_pages.empty());
        if (old.take_jobs) { // FEAT-SGT-079 (free37): carried as the page books are
            if (!region.take_jobs) region.take_jobs = std::make_unique<std::unordered_map<VAddr, u64>>();
            for (const auto& [page, taken] : *old.take_jobs) {
                if (page < begin || page >= end) continue;
                u64& now = (*region.take_jobs)[page];
                now = std::max(now, taken);
            }
            region.take_job = std::max(region.take_job, std::atomic_ref<u64>{old.take_job}.load(std::memory_order_relaxed));
        }
        if (old.take_runs) { // FEAT-SGT-079 (free40): as take_jobs
            if (!region.take_runs) {
                region.take_runs = std::make_unique<std::unordered_map<VAddr, std::pair<u64, std::array<u64, 4>>>>();
            }
            for (const auto& [page, runs] : *old.take_runs) {
                if (page < begin || page >= end) continue;
                auto& now = (*region.take_runs)[page];
                if (runs.first > now.first) now = runs;
            }
            region.take_job = std::max(region.take_job, std::atomic_ref<u64>{old.take_job}.load(std::memory_order_relaxed));
        }
    }
    // PERF-GT7-262 (SHADGT_FLUSH_REGION_CURRENT): marks held for old regions over it are filed
    // on this one (their flush copied into an old buffer, whose copy here it may follow; or the
    // old region was dropped by an unmap of part of it).
    std::vector<std::array<VAddr, 3>> fc_marks;
    if (FlushCurrentMode() != 0) FlushCurrentMerge(region, fc_marks);
    s.buffers_written = true;
    // CPU writes to it from now on are copied in before its next use.
    WatchPages(begin, end - begin);
    DropMirrors(begin, end - begin); // NAT-150: reads there use the region from now on
    NATIVE_DIAGNOSTIC(++stats.regions_made);
#if !defined(NDEBUG)
    if (end-begin >= 4_MB && !olds.empty()) {
        LOG_INFO(Render_Vulkan,
            "NAT-REGION-INIT: begin={:#x} bytes={} guest-init={} gpu-retained={} gaps={} old-regions={}",
            begin,end-begin,guest_init_bytes,end-begin-guest_init_bytes,gaps.size(),olds.size());
    }
    LOG_INFO(Render_Vulkan, "NAT-114: region {:#x}+{:#x} on the GPU ({} taken in)", begin,
             end - begin, olds.size());
#endif
    NoteHistory(begin, end - begin, 10, olds.size()); // DIAG-187 (diagnosis)
    region.made_job = make_job; // FEAT-SGT-079 (free20)
    // FEAT-SGT-079 (free35): where no region was before this make (guest memory only: not where a higher job's
    // region taken in was filled from guest memory too), for a lower job's bind (see RegionAsOfJob).
    if (make_job != 0 && Native::LockTime::Free35On()) {
        std::vector<Native::RegionInitRange> all_olds;
        all_olds.reserve(olds.size());
        for (const Region* old : olds) all_olds.push_back({old->begin, old->end});
        for (const auto gap : Native::RegionInitGaps(begin, end, all_olds)) region.made_gaps.emplace_back(gap.begin, gap.end);
    }
    std::unique_lock map_lock{buffer_map_mutex}; // OPT-010
    NoteOwnedMapChange(); // PERF-GT7-133
    auto [it, inserted] = regions.emplace(begin, std::move(region));
    if (inserted) Native::LockTime::NoteOrdered(Native::LockTime::OrdRegion); // FEAT-SGT-079 (ordered1)
    RebuildRegionIndex(); // PERF-SGT-046
    // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1): its page books are carried over by page (no event).
    NoteMapChange(olds.empty() ? MapRegionMade : olds.size() == 1 ? MapRegionGrown : MapRegionMerged,
                  begin, end);
    if (map_count && !fc_marks.empty()) { // PERF-GT7-262: the marks filed above, as a flush's
        std::vector<VAddr> fc_pages;
        for (const auto& mark : fc_marks) fc_pages.push_back(mark[0]);
        MapDownloadsSet(std::move(fc_marks));
        MapPagesSet(MapRegionDirty, std::move(fc_pages));
    }
    if (!kept.empty()) S12Retire(std::move(kept), 0); // FEAT-SGT-079 (S12): its copies are recorded
    return &it->second;
}

void NativeRenderer::SortRegionWrites() {
    V1EmitScope v1_emit{*this}; // FEAT-SGT-079 (S16): mirror intents, once the map lock is released
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::SortRegionWrites}; // DIAG-SGT-023
    // FEAT-SGT-079 (free7): looked at first; a draw without `mutex` takes it (the hard bit below)
    // before claiming the writes, so the other recorder never sees them claimed but unsorted.
    if (!has_pending_region_writes.load(std::memory_order_acquire)) {
        return;
    }
    Native::LockTime::NoteOrdered(Native::LockTime::OrdPending); // FEAT-SGT-079 (ordered1)
    if (!has_pending_region_writes.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    ++region_writes_sorted; // FEAT-SGT-094
    HitReaderCheck(); // FEAT-SGT-079 (HITS): may drop mirrors a record names
    KeepFlush keep_flush{*this}; // FEAT-SGT-079 (KEEPS): the mirrors kept here, at the end
    // FEAT-SGT-079: asked only before a mirror is dropped here (no lock held there); marking
    // pages dirty does not ask. Stack retirements ask in DropMirrors.
    std::optional<TurnStop> turn_stop;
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
    // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1): the pages filed, counted and handed to the shadow
    // with no lock held (before a mirror drop here, and at the end).
    std::vector<VAddr> map_region_pages, map_mirror_pages;
    const bool churn = ChurnOn(); // FEAT-SGT-079 (SHADGT_RECORDER_B_CHURN=1): the CPU's marks
    std::vector<VAddr> churn_region, churn_mirror;
    const auto map_flush = [&] {
        MapPagesSet(MapRegionDirty, std::move(map_region_pages));
        MapPagesSet(MapMirrorDirty, std::move(map_mirror_pages));
        map_region_pages.clear();
        map_mirror_pages.clear();
    };
    if (map_count) { // a filing reads the structure for its books only
        MapScope use{true, MapSetUse, MapBooksOnly};
        for (const auto& [begin, end] : writes) MapReadStructure(begin, end);
    }
    // FEAT-SGT-079: the books are filed under their lock. A mirror found CPU-written is dropped
    // with it released (the stop is asked with no lock held) and looked up again by its start.
    std::unique_lock books{write_books_mutex};
    for (const auto& [begin, end] : writes) {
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
                    if (map_count) map_region_pages.push_back(page); // FEAT-SGT-079
                    if (churn) churn_region.push_back(page); // FEAT-SGT-079 (CHURN)
                }
                diag_region_marks[5].fetch_add(
                    (std::min(end, region.end) - std::max(begin, region.begin) + 4095) / 4096,
                    std::memory_order_relaxed); // DIAG-GTS-411
                region.dirty_sorted = false;
                region.dirty_any.Set(!region.dirty_pages.empty()); // FEAT-SGT-079
            }
        }
        if (region_writers) { // FEAT-SGT-079 (S14): and the kept regions over it
            const bool live = first != regions.end() && first->second.begin < end && first->second.end > begin;
            if (S14FileKept(begin, end) == 0 && !live) S14NoRegion(1);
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
            bool dynamic = false;
            u64 blocked_granule=~u64{0},blocked_age=~u64{0};
            for (u64 granule = from >> 16; granule <= (to - 1) >> 16; ++granule) {
                const auto [written, first] = mirror_writes.try_emplace(granule, frame);
                if (!first && written->second != frame && frame - written->second < 600) {
                    dynamic = true;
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
            if (dynamic) {
                const VAddr key = it->first, mirror_end = mirror.end;
                books.unlock(); // FEAT-SGT-079: no stop is asked under it
                if (map_count) map_flush(); // FEAT-SGT-079: the pages filed so far go first
                if (!turn_stop) turn_stop.emplace(*this, 1); // FEAT-SGT-079: before any lock
                if (const auto found = mirrors.find(key);
                    found != mirrors.end() && found->second.end == mirror_end) {
                    Mirror& dropped = found->second;
                    if(mirror_diag)NoteMirrorDiagnostic(MirrorCpuDrop,begin,end,dropped.begin,dropped.end,unmap_generation.load(),blocked_granule,blocked_age);
                    mirror_bytes -= dropped.end - dropped.begin;
                    ChunkGateChange(dropped.begin, dropped.end); // FEAT-SGT-079
                    if (map_count) { // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1)
                        NoteMapChange(MapMirrorDroppedCpu, dropped.begin, dropped.end);
                        MapRangeCleared(MapMirrorDirty, dropped.begin, dropped.end);
                    }
                    NATIVE_DIAGNOSTIC(++stats.mirrors_dropped);
                    StampBuffers(dropped.begin, dropped.end); // FEAT-SGT-084
                    Native::MemoCountNow(Native::MemoMoveMirrorDrop);
                    buffer_log.Note(dropped.begin, dropped.end, true); // OPT-010
                    std::atomic_thread_fence(std::memory_order_release); // FEAT-SGT-079 (free45): the log before the generation
                    ++buffer_generation; // OPT-003
                    retired_watch_ranges.emplace_back(dropped.begin, dropped.end);
                    std::unique_lock map_lock{buffer_map_mutex};
                    NoteOwnedMapChange(); // PERF-GT7-133
                    MirrorErase(found); // freed once the GPU is done with it (KEEPS: kept)
                    RebuildMirrorIndex(); // PERF-SGT-046
                }
                books.lock();
                it = mirrors.lower_bound(key); // FEAT-SGT-079: the mirror after it
                continue;
            }
            for (VAddr page = from; page < to; page += 4096) {
                mirror.dirty_pages.push_back(page);
                if (map_count) map_mirror_pages.push_back(page); // FEAT-SGT-079
                if (churn) churn_mirror.push_back(page); // FEAT-SGT-079 (CHURN)
            }
            mirror.dirty_any.Set(!mirror.dirty_pages.empty()); // FEAT-SGT-079
            ++it;
        }
    }
    if (mirror_writes.size() > 1'000'000) {
        mirror_writes.clear();
    }
    books.unlock();
    if (map_count) map_flush(); // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1)
    ChurnMarks(false, false, churn_region); // FEAT-SGT-079 (SHADGT_RECORDER_B_CHURN=1)
    ChurnMarks(true, false, churn_mirror);
    if (StopRuleOn() && !turn_stop && stack_retirements.empty()) {
        stop_sort_skipped.fetch_add(1, std::memory_order_relaxed); // FEAT-SGT-079
    }
}

std::map<VAddr, NativeRenderer::Region>::iterator NativeRenderer::FirstRegion(VAddr begin) {
    MapLookup(); // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1)
    Native::LockTime::NoteFreeRead(Native::LockTime::FreeRegionLive); // FEAT-SGT-079 (free3)
    auto it = regions.upper_bound(begin);
    if (it != regions.begin() && std::prev(it)->second.end > begin) {
        --it;
    }
    return it;
}

NativeRenderer::RegionCursor NativeRenderer::RegionsFrom(VAddr begin, VAddr end, bool lookup) {
    RegionCursor cursor;
    cursor.end = end;
    cursor.last = regions.end();
    if (lookup) MapLookup(); // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1), as FirstRegion
    if (region_readers) [[unlikely]] { // FEAT-SGT-079 (S13): a recorder in a job reads its view
        cursor.from_view = S13Over(begin, end, S13KindWalk, cursor.view);
        if (cursor.from_view) return cursor;
    }
    Native::LockTime::NoteFreeRead(Native::LockTime::FreeRegionLive); // FEAT-SGT-079 (free3)
    cursor.it = regions.upper_bound(begin);
    if (cursor.it != regions.begin() && std::prev(cursor.it)->second.end > begin) --cursor.it;
    return cursor;
}

NativeRenderer::Region* NativeRenderer::RegionAt(VAddr begin) {
    if (region_readers) [[unlikely]] { // FEAT-SGT-079 (S13)
        RegionList at;
        if (S13Over(begin, begin + 1, S13KindAt, at)) {
            return !at.empty() && at.front()->begin == begin ? at.front() : nullptr;
        }
    }
    Native::LockTime::NoteFreeRead(Native::LockTime::FreeRegionLive); // FEAT-SGT-079 (free3)
    const auto found = regions.find(begin);
    return found != regions.end() ? &found->second : nullptr;
}

std::map<VAddr, NativeRenderer::Mirror>::iterator NativeRenderer::FirstMirror(VAddr begin) {
    MapLookup(); // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1)
    Native::LockTime::NoteFreeRead(Native::LockTime::FreeMirrorLive); // FEAT-SGT-079 (free3)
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
    if (mirror_view) V1Rebuilt(); // FEAT-SGT-079 (S16): the change as a job-stamped intent
    MapsChanged(); // FEAT-SGT-079: see MapsReady
}

NativeRenderer::Mirror* NativeRenderer::MirrorHolding(VAddr address, u64 size) {
    Mirror* const found = MirrorHoldingAnswer(address, size);
    if (validate) [[unlikely]] ValNote(1, address, size, found); // FEAT-SGT-079 (free3)
    return found;
}

namespace {
/// FEAT-SGT-079 (free19): where this thread's last mirror answer came from (1 its view, 0 the live index).
thread_local u32 t_mirror_from_view = 0;
} // namespace

NativeRenderer::Mirror* NativeRenderer::MirrorHoldingAnswer(VAddr address, u64 size) {
    MapLookup(); // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1)
    t_mirror_from_view = 0;
    if (mirror_view) { // FEAT-SGT-079 (S16): a recorder in a job answers from its view
        Mirror* found = nullptr;
        if (V1Holding(address, size, found)) {
            t_mirror_from_view = 1;
            return found;
        }
    }
    Native::LockTime::NoteFreeRead(Native::LockTime::FreeMirrorLive); // FEAT-SGT-079 (free2)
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
    std::scoped_lock books{write_books_mutex}; // FEAT-SGT-079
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
    ChunkGateBind(address, size); // FEAT-SGT-079
    MapReadStructure(address, address + size); // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1)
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
    u32 from_view = t_mirror_from_view; // FEAT-SGT-079 (free19): this answer's source, for the log below
    if (mirror && mirror->dirty_any.Any() && !Ctx().stream.list) { // FEAT-SGT-079: no lock
        Begin(); // a new list makes the pending mirrors first (they can take this one in)
        mirror = MirrorHolding(address, size);
        from_view = t_mirror_from_view;
    }
    // FEAT-SGT-079 (free9): a released mirror (KEEPS freed its buffer; the shell stays 2 s) is not
    // bound: free8 crashed here on its null buffer (read of 0). Read in place instead (counted,
    // must be 0 now that KEEPS waits for the jobs in flight).
    const auto released = [&] {
        if (mirror->buffer) return false;
        KeepTouchMirror(*mirror);
        KeepReleasedBind();
        // FEAT-SGT-079 (free19): where the released mirror came from (the first 16 of the run).
        static std::atomic<u32> logged{0};
        if (logged.fetch_add(1, std::memory_order_relaxed) < 16) {
            LOG_ERROR(Render_Vulkan,
                      "FEAT-SGT-079 free19 released mirror bound: {:#x}+{:#x} (mirror {:#x}-{:#x}, keep state {}, taken out by job {}) "
                      "answered by {}; job {} owner {}, {}",
                      address, size, mirror->begin, mirror->end,
                      u32(std::atomic_ref<u8>{mirror->keep_state}.load(std::memory_order_acquire)), mirror->dropped_job,
                      from_view ? "this recorder's mirror view (V1Holding)" : "the live index", ClearedMetaJob(),
                      ThreadOwner(), Native::LockTime::FreeStretchNow() ? "without `mutex`" : "holding `mutex`");
        }
        g_mirror_miss = 2;
        return true;
    };
    if (mirror) {
        if (released()) return std::nullopt;
        if (!RefreshMirror(*mirror)) {
            g_mirror_miss = 2;
            return std::nullopt;
        }
        if (released()) return std::nullopt; // RefreshMirror may wait for `mutex`
        MirrorStamp(*mirror); // FEAT-SGT-079 (stamps1)
        // FEAT-SGT-079 (free15): the buffer read once, after the stamp; free14 (FREE=2) read it null
        // here after released() had seen it set (KEEPS's sweep reset it meanwhile; see Sweep's
        // second flight mark): released then, read in place.
        const Native::Rhi::Buffer* const buffer = mirror->buffer.get();
        if (!buffer) {
            released();
            return std::nullopt;
        }
        NATIVE_DIAGNOSTIC(++stats.mirror_binds);
        Ctx().memo_kind = MemoKind::Mirror; // OPT-003
        Ctx().memo_mirror = mirror;
        return std::pair{vk::Buffer{Handle<VkBuffer_T>(buffer->NativeHandle())}, u64{address - mirror->begin}};
    }
    // Not mirrored: a range bound in an earlier frame too gets a mirror at the start of the next
    // list (read in place until then).
    // FEAT-SGT-079 (free3): no mark. The candidate books are under mirror_queue_mutex, IsDynamic
    // under write_books_mutex (own locks); ClampRangeSize returns at once under 1 GiB (it is never
    // more here); the queue is commuting (OrdMirrorQueue); every branch answers "read in place".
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
    const VAddr end = Common::AlignUp(address + std::max(size, reach), 4096);
    // FEAT-SGT-079: the candidate books under their own lock; nothing else is called with it held.
    VAddr candidate_end = end;
    u32 seen = 0; // 1 new, 2 looked at this frame already
    {
        std::scoped_lock lock{mirror_queue_mutex};
        if (mirror_candidates.size() > 65536) {
            mirror_candidates.clear(); // per-frame data at ever-new addresses
        }
        const auto [it, inserted] = mirror_candidates.try_emplace(begin, MirrorCandidate{end, frame});
        MirrorCandidate& candidate = it->second;
        if (inserted) {
            seen = 1;
        } else {
            candidate.end = std::max(candidate.end, end);
            candidate_end = candidate.end;
            if (candidate.frame == frame) {
                seen = 2;
            } else {
                candidate.frame = frame; // looked at again next frame at the earliest
            }
        }
    }
    const bool mirror_diag=MirrorDiagnosticEnabled();
    if (seen == 1) {
        if(mirror_diag)NoteMirrorDiagnostic(MirrorCandidateNew,address,address+size,begin,end,unmap_generation.load());
        g_mirror_miss = 3;
        return std::nullopt;
    }
    if (seen == 2) {
        if(mirror_diag)NoteMirrorDiagnostic(MirrorCandidateSameFrame,address,address+size,begin,candidate_end,unmap_generation.load());
        g_mirror_miss = 4;
        return std::nullopt;
    }
    u64 blocked_granule=~u64{0},blocked_age=~u64{0};
    if (IsDynamic(begin, candidate_end,mirror_diag?&blocked_granule:nullptr,mirror_diag?&blocked_age:nullptr)) {
        if(mirror_diag)NoteMirrorDiagnostic(MirrorCandidateDynamic,address,address+size,begin,candidate_end,unmap_generation.load(),blocked_granule,blocked_age);
        g_mirror_miss = 5;
        return std::nullopt;
    }
    {
        std::scoped_lock lock{mirror_queue_mutex};
        pending_mirrors.emplace_back(begin, candidate_end);
        Native::LockTime::NoteOrdered(Native::LockTime::OrdMirrorQueue); // FEAT-SGT-079 (ordered1)
        mirror_candidates.erase(begin);
    }
    NoteMapChange(MapPendingQueued); // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1)
    if(mirror_diag)NoteMirrorDiagnostic(MirrorCandidateQueued,address,address+size,begin,candidate_end,unmap_generation.load());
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

// FEAT-SGT-079 (free34): a mirror is filled in the list of the job that made it or took its dirty pages, at that job's
// place on the GPU. With the turn skipped a lower job can arrive after a higher one did that (a regrown mirror the
// lower job's view answers from the live index; pages the higher job took first): bound, its draw would read the
// buffer before that fill (another range's bytes in a reused buffer, or the pages before the CPU's write). The fill's
// job is kept on the mirror; a lower job's draw reads guest memory in place instead (job numbers only: nothing waits).
bool NativeRenderer::MirrorFilledLater(const Mirror& mirror) {
    if (!Native::LockTime::Free34On()) return false;
    const u64 job = ClearedMetaJob();
    if (job == 0) return false;
    // The taker stores its job before it clears the dirty flag (under the books lock): read after the flag.
    return std::atomic_ref<u64>{const_cast<u64&>(mirror.filled_job)}.load(std::memory_order_seq_cst) > job;
}

void NativeRenderer::NoteMirrorFilled(Mirror& mirror, u8 kind) {
    if (!Native::LockTime::Free34On()) return;
    const u64 job = ClearedMetaJob();
    if (job == 0) {
        mirror_later[3].fetch_add(1, std::memory_order_relaxed);
        return;
    }
    std::atomic_ref<u64> filled{mirror.filled_job};
    u64 seen = filled.load(std::memory_order_relaxed);
    while (seen < job && !filled.compare_exchange_weak(seen, job, std::memory_order_seq_cst)) {
    }
    if (seen <= job) std::atomic_ref<u8>{mirror.filled_kind}.store(kind, std::memory_order_relaxed);
    if (kind == 1) { // FEAT-SGT-079 (free40): the make's job, apart from later takes
        std::atomic_ref<u64> made{mirror.made_job};
        u64 had = made.load(std::memory_order_relaxed);
        while (had < job && !made.compare_exchange_weak(had, job, std::memory_order_seq_cst)) {
        }
    }
}

bool NativeRenderer::MirrorRefusedLater(const Mirror& mirror) {
    if (!MirrorFilledLater(mirror)) return false;
    mirror_later[0].fetch_add(1, std::memory_order_relaxed);
    if (std::atomic_ref<u8>{const_cast<u8&>(mirror.filled_kind)}.load(std::memory_order_relaxed) == 2) {
        mirror_later[1].fetch_add(1, std::memory_order_relaxed);
        if (mirror.dirty_any.Any()) mirror_later[2].fetch_add(1, std::memory_order_relaxed);
    }
    return true;
}

// FEAT-SGT-079 (free35): the region half of free34. A region is filled by the list of the job that made it (its copy of
// the regions it took in and of guest memory), at that job's place on the GPU. With the turn skipped a lower job can
// arrive after a higher one made a region over the range it reads (free10's "took out the extent that the higher job
// made"): bound, its draw reads the new buffer before that fill. As of the lower job the range was in the regions the
// make took in (S12 keeps them, buffers whole, until every lower job is recorded) or in guest memory (no region there
// before the make, none taken out by a higher job kept over it): a read is bound there instead. Job numbers only: nothing waits, no order is asked.
bool NativeRenderer::RegionMadeLater(const Region& region) {
    if (!Native::LockTime::Free35On()) return false;
    const u64 job = ClearedMetaJob();
    return job != 0 && region.made_job > job; // made_job is set before the region is published
}

void NativeRenderer::NoteRegionTaken(Region& region) {
    if (!Native::LockTime::Free35On() || !Native::LockTime::Timed()) return; // FEAT-SGT-079 (free36): counting only
    const u64 job = ClearedMetaJob();
    if (job == 0) return;
    std::atomic_ref<u64> taken{region.take_job};
    u64 seen = taken.load(std::memory_order_relaxed);
    while (seen < job && !taken.compare_exchange_weak(seen, job, std::memory_order_relaxed)) {
    }
}

std::optional<std::pair<vk::Buffer, u64>> NativeRenderer::RegionAsOfJob(const Region& region, VAddr address, u64 size) {
    const u64 job = ClearedMetaJob();
    const VAddr end = address + size;
    const auto count = [&](u32 i) { // FEAT-SGT-079 (free36): counting only (LOCKTIME=1)
        if (Native::LockTime::Timed()) region_later[i].fetch_add(1, std::memory_order_relaxed);
    };
    const Region* at = &region; // made by a job above this one
    for (u32 hop = 0; hop < 8; ++hop) {
        // Guest memory there before the make: in place, as the make's own copy reads it.
        const bool in_gap = std::ranges::any_of(at->made_gaps, [&](const auto& g) {
            return g.first <= address && end <= g.second;
        });
        // Only with nothing a higher job (or a drop with no job) took out kept over it: a region gone since may have
        // held GPU data there that guest memory lacks.
        if (in_gap && S12() && !S12KeptAbove(job, address, end)) { // (without S12 nothing taken out is known)
            auto* direct = r.buffer_cache.GetDirectMemory();
            if (direct && direct->EnsureImported(address, size)) {
                if (const auto found = direct->FindBuffer(address, size)) {
                    count(1);
                    Ctx().last_bound = Bound::InPlace;
                    return std::pair{found->first->Handle(), found->second};
                }
            }
            count(2);
            return std::nullopt;
        }
        if (in_gap) { // a region taken out above this job may have been there
            count(3);
            return std::nullopt;
        }
        if (std::ranges::any_of(at->made_gaps, [&](const auto& g) { return g.first < end && address < g.second; })) {
            count(2); // part guest memory, part a region taken in
            return std::nullopt;
        }
        std::vector<const Region*> sources;
        S12KeptOf(at->made_job, address, end, sources);
        if (sources.size() != 1) {
            count(sources.empty() ? 3 : 2);
            return std::nullopt;
        }
        const Region* source = sources.front();
        if (source->begin > address || source->end < end) {
            count(2);
            return std::nullopt;
        }
        if (source->made_job > job) { // made by a later job as well: what that make took in
            at = source;
            continue;
        }
        bool due = false;
        {
            std::scoped_lock books{write_books_mutex};
            due = std::ranges::any_of(source->dirty_pages, [&](VAddr page) { return page < end && page + 4096 > address; });
        }
        if (due) {
            count(3);
            return std::nullopt;
        }
        count(0);
        Ctx().last_bound = Bound::Region;
        return std::pair{vk::Buffer{Handle<VkBuffer_T>(source->buffer->NativeHandle())}, u64{address - source->begin}};
    }
    count(3);
    return std::nullopt;
}

void NativeRenderer::CopyGuestInto(Stream& s, vk::Buffer dst, VAddr dst_begin, VAddr from, VAddr to) {
    // FEAT-SGT-079 (free37): as MakeRegion's gaps: read at GPU time through an imported view, else copied now.
    auto* direct = r.buffer_cache.GetDirectMemory();
    const u64 bytes_all = to - from;
    bool imported = direct && direct->EnsureImported(from, bytes_all);
    if (imported) {
        imported = direct->ForEachPart(from, bytes_all, [&](const VideoCore::Buffer& view, u64 view_offset, u64 offset, u64 bytes) {
            s.cmd.copyBuffer(view.Handle(), dst,
                             vk::BufferCopy{.srcOffset = view_offset, .dstOffset = from - dst_begin + offset, .size = bytes});
        });
    }
    if (!imported) {
        s.list->Barrier(Native::Rhi::ScopeTransfer, Native::Rhi::ScopeTransfer); // over any partial copy
        for (u64 offset = 0; offset < bytes_all;) {
            const u64 bytes = NativeRegionUploadStep(bytes_all - offset, ChunkSize());
            const auto [upload, upload_offset, data] = Allocate(bytes, 4);
            r.memory->CopySparseMemory(from + offset, data, bytes);
            s.cmd.copyBuffer(upload, dst,
                             vk::BufferCopy{.srcOffset = upload_offset, .dstOffset = from - dst_begin + offset, .size = bytes});
            offset += bytes;
        }
    }
}

// FEAT-SGT-079 (free37, SHADGT_RECORDER_B_FREE37_OWN=0: as free36): free22's take-in could not carry what the later
// job (and the ones after it) wrote into its region by GPU work: their commands replay after this job's copy, and from
// then on every job above them bound the new region without those bytes (free36's page copy never had a page to copy:
// the bytes were GPU-written). The make is refused for a read (MakeRegion) and the read gets a buffer of its own, filled
// as of its job: regions made by this job or lower from their buffers (refreshed first), a later job's region from
// what its make took in (S12 keeps it until this job is recorded) and guest memory where nothing was before it, ranges
// with no region from guest memory. Nothing to wait for, no order asked: by job numbers.
std::optional<std::pair<vk::Buffer, u64>> NativeRenderer::Free37Own(VAddr address, u64 size) {
    const u64 job = ClearedMetaJob();
    const VAddr end = address + size;
    const auto count = [&](u32 i, u64 n = 1) {
        if (Native::LockTime::Timed()) free37_counts[i].fetch_add(n, std::memory_order_relaxed);
    };
    if (job == 0 || size == 0 || size > 256_MB || !S12() || Ctx().commit.queueing || !r.buffer_cache.GetDirectMemory()) {
        count(2);
        return std::nullopt;
    }
    struct Over {
        Region* region;
        VAddr from, to;
    };
    std::vector<Over> over;
    {
        std::shared_lock map_lock{buffer_map_mutex};
        auto it = regions.upper_bound(address);
        if (it != regions.begin() && std::prev(it)->second.end > address) --it;
        for (; it != regions.end() && it->second.begin < end; ++it) {
            if (it->second.end <= address) continue;
            over.push_back({&it->second, std::max(it->second.begin, address), std::min(it->second.end, end)});
        }
    }
    struct Part {
        VAddr from, to;
        const Region* source; ///< null: guest memory
    };
    std::vector<Part> parts;
    std::vector<VAddr> overlay; // pages copied from guest memory over a source copy (CPU writes the source never saw)
    std::vector<Region*> lower;
    const auto guest = [&](VAddr from, VAddr to) {
        if (from >= to) return true;
        if (S12KeptAbove(job, from, to)) return false; // a region taken out above this job may have held GPU bytes
        parts.push_back({from, to, nullptr});
        return true;
    };
    VAddr at = address;
    for (const Over& o : over) {
        if (!guest(at, o.from)) {
            count(2);
            return std::nullopt;
        }
        at = o.to;
        if (o.region->made_job <= job) {
            lower.push_back(o.region);
            parts.push_back({o.from, o.to, o.region});
            continue;
        }
        // A later job's region: as of this job, what its make took in and the guest memory it filled from.
        std::vector<std::pair<VAddr, VAddr>> pieces;
        for (const auto& [g_begin, g_end] : o.region->made_gaps) {
            const VAddr from = std::max(g_begin, o.from), to = std::min(g_end, o.to);
            if (from >= to) continue;
            if (!guest(from, to)) {
                count(2);
                return std::nullopt;
            }
            pieces.emplace_back(from, to);
        }
        std::vector<const Region*> sources;
        S12KeptOf(o.region->made_job, o.from, o.to, sources);
        for (const Region* source : sources) {
            const VAddr from = std::max(source->begin, o.from), to = std::min(source->end, o.to);
            if (from >= to) continue;
            if (source->made_job > job) { // made later as well (no chain followed)
                count(2);
                return std::nullopt;
            }
            parts.push_back({from, to, source});
            pieces.emplace_back(from, to);
            std::scoped_lock books{write_books_mutex};
            for (const VAddr page : source->dirty_pages) {
                if (page + 4096 > from && page < to) overlay.push_back(page);
            }
            if (o.region->taken_since_make) {
                for (const VAddr page : *o.region->taken_since_make) {
                    if (page + 4096 > from && page < to) overlay.push_back(page);
                }
            }
        }
        std::ranges::sort(pieces);
        VAddr covered = o.from;
        for (const auto& [from, to] : pieces) {
            if (from > covered) break;
            covered = std::max(covered, to);
        }
        if (covered < o.to) { // part of it in nothing its make took in and in no gap: not known as of this job
            count(2);
            return std::nullopt;
        }
    }
    if (!guest(at, end)) {
        count(2);
        return std::nullopt;
    }
    for (Region* region : lower) {
        const VAddr from = std::max(region->begin, address), to = std::min(region->end, end);
        RefreshRegion(*region, from, to - from);
    }
    auto buffer = device->CreateBuffer({.size = size,
        .usage = Native::Rhi::BufferUsageStorage | Native::Rhi::BufferUsageVertex | Native::Rhi::BufferUsageIndex |
                 Native::Rhi::BufferUsageIndirect | Native::Rhi::BufferUsageTransferSrc |
                 Native::Rhi::BufferUsageTransferDst,
        .memory = Native::Rhi::MemoryKind::DeviceLocal, .name = "free37 own"});
    if (!buffer) {
        count(2);
        return std::nullopt;
    }
    const vk::Buffer dst{Handle<VkBuffer_T>(buffer->NativeHandle())};
    Native::LockTime::NoteFreeRead(Native::LockTime::FreeRegionWork); // as a refresh's copies (a draw takes `mutex`)
    Stream& s = Begin();
    GlobalBarrier();
    for (const Part& part : parts) {
        if (!part.source) continue;
        s.cmd.copyBuffer(vk::Buffer{Handle<VkBuffer_T>(part.source->buffer->NativeHandle())}, dst,
                         vk::BufferCopy{.srcOffset = part.from - part.source->begin, .dstOffset = part.from - address,
                                        .size = part.to - part.from});
    }
    for (const Part& part : parts) {
        if (!part.source) CopyGuestInto(s, dst, address, part.from, part.to);
    }
    std::ranges::sort(overlay);
    overlay.erase(std::unique(overlay.begin(), overlay.end()), overlay.end());
    if (!overlay.empty()) {
        s.list->Barrier(Native::Rhi::ScopeTransfer, Native::Rhi::ScopeTransfer); // over the source copies
        for (size_t i = 0; i < overlay.size();) {
            size_t j = i + 1;
            while (j < overlay.size() && overlay[j] == overlay[j - 1] + 4096) ++j;
            const VAddr from = std::max(overlay[i], address), to = std::min(overlay[j - 1] + 4096, end);
            if (from < to) CopyGuestInto(s, dst, address, from, to);
            i = j;
        }
        count(3, overlay.size());
    }
    s.buffers_written = true;
    s.keep.push_back(std::move(buffer)); // freed once the list ran
    count(1);
    Ctx().last_bound = Bound::Region;
    return std::pair{dst, u64{0}};
}

// FEAT-SGT-079 (free37, SHADGT_RECORDER_B_FREE37_TAKE=0: as free36): with the turn skipped a later job can take a
// region's CPU-written pages first (its refresh copies them in its own list, which replays after this one); this job
// then finds nothing due and its draws read the bytes from before the CPU write ([4]: "region binds after a later
// job's page take"). The pages a later job took are copied in again from guest memory in this job's list. By job
// numbers only (the later job's copy of the same bytes stays).
void NativeRenderer::Free37Retake(Region& region, VAddr address, u64 size) {
    const u64 job = ClearedMetaJob();
    if (job == 0 || std::atomic_ref<u64>{region.take_job}.load(std::memory_order_relaxed) <= job) return;
    if (Ctx().commit.queueing) return; // the queued refresh comes here again at the commit
    const VAddr from = std::max(address, region.begin), to = std::min(region.end, address + size);
    if (from >= to) return;
    auto& c = Ctx();
    if (c.free37_job != job) {
        c.free37_retaken.clear();
        c.free37_job = job;
    }
    std::vector<VAddr> pages;
    std::vector<std::pair<VAddr, std::array<u64, 4>>> run_pages; // FEAT-SGT-079 (free40)
    u64 gpu_written = 0;
    {
        std::scoped_lock books{write_books_mutex};
        if (region.take_runs && Native::LockTime::Free40RunsOn()) { // FEAT-SGT-079 (free40): pages taken by runs
            const u64 range_pages = (to - Common::AlignDown(from, 4096) + 4095) / 4096;
            const auto later_runs = [&](VAddr page, const std::pair<u64, std::array<u64, 4>>& runs) {
                if (runs.first > job) run_pages.emplace_back(page, runs.second);
            };
            if (region.take_runs->size() < range_pages) {
                for (const auto& [page, runs] : *region.take_runs) {
                    if (page + 4096 > from && page < to) later_runs(page, runs);
                }
            } else {
                for (VAddr page = Common::AlignDown(from, 4096); page < to; page += 4096) {
                    if (const auto it = region.take_runs->find(page); it != region.take_runs->end()) {
                        later_runs(page, it->second);
                    }
                }
            }
        }
        if (!region.take_jobs) goto books_read;
        const auto later = [&](VAddr page, u64 taken) {
            if (taken <= job) return;
            pages.push_back(page);
            if (region.gpu_pages->contains(page)) ++gpu_written;
        };
        const u64 range_pages = (to - Common::AlignDown(from, 4096) + 4095) / 4096;
        if (region.take_jobs->size() < range_pages) {
            for (const auto& [page, taken] : *region.take_jobs) {
                if (page + 4096 > from && page < to) later(page, taken);
            }
        } else {
            for (VAddr page = Common::AlignDown(from, 4096); page < to; page += 4096) {
                if (const auto it = region.take_jobs->find(page); it != region.take_jobs->end()) later(page, it->second);
            }
        }
    }
books_read:
    const auto retaken = [&](VAddr page) {
        return std::ranges::find(c.free37_retaken, std::pair{region.begin, page}) != c.free37_retaken.end();
    };
    std::erase_if(pages, retaken);
    std::ranges::sort(pages);
    // FEAT-SGT-079 (free40): a page copied whole here, or already this job, needs no runs.
    std::erase_if(run_pages, [&](const auto& run) {
        return retaken(run.first) || std::ranges::binary_search(pages, run.first);
    });
    if (pages.empty() && run_pages.empty()) return;
    for (const VAddr page : pages) c.free37_retaken.emplace_back(region.begin, page);
    for (const auto& run : run_pages) c.free37_retaken.emplace_back(region.begin, run.first);
    Native::LockTime::NoteFreeRead(Native::LockTime::FreeRegionWork); // as the refresh's own copies (a draw takes `mutex`)
    const vk::Buffer dst{Handle<VkBuffer_T>(region.buffer->NativeHandle())};
    Stream& s = Begin();
    GlobalBarrier();
    for (size_t i = 0; i < pages.size();) {
        size_t j = i + 1;
        while (j < pages.size() && pages[j] == pages[j - 1] + 4096) ++j;
        const VAddr run_from = std::max(pages[i], region.begin), run_to = std::min(pages[j - 1] + 4096, region.end);
        if (run_from < run_to) CopyGuestInto(s, dst, region.begin, run_from, run_to);
        i = j;
    }
    u64 run_bytes = 0;
    for (const auto& [page, mask] : run_pages) { // FEAT-SGT-079 (free40): each run of set pieces
        for (u32 piece = 0; piece < 256;) {
            if (!(mask[piece / 64] >> (piece % 64) & 1)) {
                ++piece;
                continue;
            }
            u32 last = piece + 1;
            while (last < 256 && (mask[last / 64] >> (last % 64) & 1)) ++last;
            const VAddr run_from = std::max(page + piece * 16, region.begin);
            const VAddr run_to = std::min({page + VAddr{last} * 16, region.end, page + 4096});
            if (run_from < run_to) {
                CopyGuestInto(s, dst, region.begin, run_from, run_to);
                run_bytes += run_to - run_from;
            }
            piece = last;
        }
    }
    s.buffers_written = true;
    if (Native::LockTime::Timed() && !run_pages.empty()) {
        free40_counts[0].fetch_add(1, std::memory_order_relaxed);
        free40_counts[1].fetch_add(run_pages.size(), std::memory_order_relaxed);
        free40_counts[2].fetch_add(run_bytes, std::memory_order_relaxed);
    }
    if (Native::LockTime::Timed() && !pages.empty()) {
        free37_counts[4].fetch_add(1, std::memory_order_relaxed);
        free37_counts[5].fetch_add(pages.size(), std::memory_order_relaxed);
        free37_counts[6].fetch_add(gpu_written, std::memory_order_relaxed);
    }
}

// FEAT-SGT-079 (free40, SHADGT_RECORDER_B_FREE40_MIRROR=0: as free39): free34 read a lower job's bind of a mirror in
// place once a later job took its dirty pages (the take's copy is in the later job's list, which replays after this
// one). In place the GPU reads guest memory as it is at replay, not the mirror the job's earlier work left. Here the
// mirror is bound instead, with the pages later jobs took and the pages still due copied in from guest memory in this
// job's list (left due for their taker; once per page and job). A mirror a later job made holds nothing as of this job:
// still read in place. Job numbers only: nothing waits.
bool NativeRenderer::Free40MirrorAsOf(Mirror& mirror) {
    if (!Native::LockTime::Free40MirrorOn()) return false;
    const auto in_place = [&] {
        if (Native::LockTime::Timed()) free40_counts[5].fetch_add(1, std::memory_order_relaxed);
        return false;
    };
    const u64 job = ClearedMetaJob();
    if (job == 0 || !mirror.buffer) return in_place();
    // Bindings being queued: done at the commit (RefreshMirror again, with queueing off), as a take is.
    if (Ctx().commit.queueing) {
        if (Ctx().stream.list && QueueCommit(CommitKind::RefreshMirror, &mirror)) return true;
        return in_place();
    }
    if (std::atomic_ref<u64>{mirror.made_job}.load(std::memory_order_seq_cst) > job) return in_place();
    if (!r.buffer_cache.GetDirectMemory()) return in_place();
    auto& c = Ctx();
    if (c.free40_job != job) {
        c.free40_mirror_retaken.clear();
        c.free40_job = job;
    }
    std::vector<VAddr> pages;
    bool later = false;
    {
        std::scoped_lock books{write_books_mutex};
        if (mirror.take_jobs) {
            for (const auto& [page, taken] : *mirror.take_jobs) {
                if (taken > job) pages.push_back(page), later = true;
            }
        }
        pages.insert(pages.end(), mirror.dirty_pages.begin(), mirror.dirty_pages.end());
    }
    if (!later && pages.empty()) return in_place(); // the later fill's pages are not in the book
    std::ranges::sort(pages);
    pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
    const VAddr mirror_begin = mirror.begin, mirror_end = mirror.end;
    std::erase_if(pages, [&](VAddr page) {
        return page + 4096 <= mirror_begin || page >= mirror_end ||
               std::ranges::find(c.free40_mirror_retaken, std::pair{mirror_begin, page}) != c.free40_mirror_retaken.end();
    });
    Native::LockTime::NoteFreeRead(Native::LockTime::FreeMirrorDirty); // as a take's copies (a draw takes `mutex`)
    const u64 generation = buffer_generation;
    Stream& s = Begin();
    if (buffer_generation != generation || MirrorHolding(mirror_begin, mirror_end - mirror_begin) != &mirror) {
        return in_place(); // the maps changed at Begin
    }
    if (!pages.empty()) {
        GlobalBarrier();
        const vk::Buffer dst{Handle<VkBuffer_T>(mirror.buffer->NativeHandle())};
        for (size_t i = 0; i < pages.size();) {
            size_t j = i + 1;
            while (j < pages.size() && pages[j] == pages[j - 1] + 4096) ++j;
            const VAddr from = std::max(pages[i], mirror_begin), to = std::min(pages[j - 1] + 4096, mirror_end);
            if (from < to) CopyGuestInto(s, dst, mirror_begin, from, to);
            i = j;
        }
        for (const VAddr page : pages) c.free40_mirror_retaken.emplace_back(mirror_begin, page);
        s.buffers_written = true;
    }
    if (Native::LockTime::Timed()) {
        free40_counts[3].fetch_add(1, std::memory_order_relaxed);
        free40_counts[4].fetch_add(pages.size(), std::memory_order_relaxed);
    }
    return true;
}

bool NativeRenderer::RefreshMirror(Mirror& mirror) {    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::RefreshMirror}; // DIAG-SGT-023
    { Native::CpuStackRegistry::Lease lease{Native::CpuStacks()};
      if (!lease.Allowed(mirror.begin, mirror.end)) return false; }
    if (!mirror.dirty_any.Any()) { // FEAT-SGT-079: the per-bind test, with no lock
        if (MirrorRefusedLater(mirror)) return Free40MirrorAsOf(mirror); // FEAT-SGT-079 (free34; free40: as of the job)
        if (map_count) MapReadPages(MapMirrorDirty, mirror.begin, mirror.end, MapValue); // FEAT-SGT-079
        return true;
    }
    if (MirrorRefusedLater(mirror)) return Free40MirrorAsOf(mirror); // FEAT-SGT-079 (free34): pages left for the later job
    Native::LockTime::NoteFreeRead(Native::LockTime::FreeMirrorDirty); // FEAT-SGT-079 (free1)
    // PERF-SGT-062: with a list open (no Begin() that could make or drop mirrors), the pages are
    // copied at the commit; a failure there binds the work again at once.
    if (Ctx().stream.list && QueueCommit(CommitKind::RefreshMirror, &mirror)) {
        return true;
    }
    const VAddr mirror_begin = mirror.begin, mirror_end = mirror.end;
    Mirror* const original = &mirror;
    auto* direct = r.buffer_cache.GetDirectMemory();
    if (!direct) return false;
    // FEAT-SGT-079: copies are recorded with the other recorder at rest (asked with no lock
    // held); the generation test below and the pages taken under the lock look again after.
    TurnStop turn_stop{*this, 7};
    if (turn_stop.Changed()) return false; // FEAT-SGT-079: the other recorder changed the maps
    const u64 generation = buffer_generation;
    Stream& s = Begin();
    if (buffer_generation != generation ||
        MirrorHolding(mirror_begin, mirror_end - mirror_begin) != original) return false;
    std::vector<VAddr> pages;
    {
        std::scoped_lock books{write_books_mutex}; // FEAT-SGT-079
        pages.swap(mirror.dirty_pages);
        // FEAT-SGT-079 (free34): the take's job before the flag is cleared (a reader that finds it clear sees it).
        if (!pages.empty()) NoteMirrorFilled(mirror, 2);
        if (const u64 job = ClearedMetaJob(); job != 0 && !pages.empty() && Native::LockTime::Free40MirrorOn()) {
            if (!mirror.take_jobs) mirror.take_jobs = std::make_unique<std::unordered_map<VAddr, u64>>();
            for (const VAddr page : pages) { // FEAT-SGT-079 (free40): for lower jobs' binds (Free40MirrorAsOf)
                u64& taken = (*mirror.take_jobs)[page];
                taken = std::max(taken, job);
            }
        }
        mirror.dirty_any.Set(false);
    }
    if (pages.empty()) {
        if (MirrorRefusedLater(mirror)) return Free40MirrorAsOf(mirror); // FEAT-SGT-079 (free34): taken by a later job meanwhile
        if (map_count) MapReadPages(MapMirrorDirty, mirror_begin, mirror_end, MapValue); // FEAT-SGT-079
        S9Use(true, mirror_begin, mirror_end); // FEAT-SGT-079 (S9): checked against the sequencer's book
        return true; // FEAT-SGT-079: copied by the other recorder meanwhile
    }
    GateNote(GateSite::MirrorPages); // FEAT-SGT-079
    // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1): the take, counted and noted for the shadow.
    MapWorkClock map_clock;
    // FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=9, S9): a page ticket: this recorder claims the
    // pages, re-arms and reads (or plans the import copies) as before and records no copy; the
    // sequencer copies at the slot left where the copies end, from its own book.
    std::unique_ptr<MapTakeNote> s9_note;
    const bool s9 = map_count && S9Here();
    if (map_count && !s9 && S9()) S9Left(true, 0); // no owner's ring replays this list
    if (map_count) {
        MapReadPages(MapMirrorDirty, mirror_begin, mirror_end, MapShape);
        auto note = std::make_unique<MapTakeNote>();
        note->mirror = true;
        note->begin = mirror_begin;
        note->end = note->limit = mirror_end;
        note->frame = frame;
        note->pages = pages;
        std::ranges::sort(note->pages);
        note->pages.erase(std::unique(note->pages.begin(), note->pages.end()), note->pages.end());
        for (const VAddr page : note->pages) {
            MapStampPage(MapMirrorDirty, page, true);
            if (page < mirror_end) map_clock.bytes += std::min<u64>(4096, mirror_end - page);
        }
        MapCountMarks(MapMirrorDirty, false, note->pages.size());
        MapStartWork(map_clock, true, note->pages.size());
        note->take_seq = note->consume_seq = note->decide_seq = MapSeq();
        if (s9) {
            s9_note = std::move(note);
        } else {
            MapTakeDone(std::move(note));
        }
    }
    Native::LockTime::NoteOrdered(Native::LockTime::OrdTake); // FEAT-SGT-079 (ordered1)
    if (ChurnOn()) [[unlikely]] { // FEAT-SGT-079 (SHADGT_RECORDER_B_CHURN=1): before the flush in
        std::vector<VAddr> taken(pages); // GlobalBarrier marks pages for the next take
        std::ranges::sort(taken);
        taken.erase(std::unique(taken.begin(), taken.end()), taken.end());
        ChurnMirrorTake(mirror_begin, mirror_end, taken);
    }
    GlobalBarrier();
    const bool copied = CopiedMirrors(); // PERF-SGT-265
    const vk::Buffer dst{Handle<VkBuffer_T>(mirror.buffer->NativeHandle())};
    const auto s9_publish = [&] { // FEAT-SGT-079 (S9): the slot, with the copies planned so far
        if (!s9_note) return;
        s9_note->dst = dst;
        s9_note->base = mirror.begin;
        s9_note->bytes_read = map_clock.bytes;
        // Numbered here: the write-back flush in GlobalBarrier noted pages after the take.
        s9_note->decide_seq = MapSeq();
        S9Slot(s, std::move(s9_note), map_clock.start);
    };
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
        if (!copied) {
            direct->ForEachPart(run_begin, run_end - run_begin,
                                [&](const VideoCore::Buffer& view, u64 view_offset, u64 offset,
                                    u64 bytes) {
                                    if (s9_note) { // FEAT-SGT-079 (S9)
                                        s9_note->mirror_copies.push_back(
                                            {view.Handle(), view_offset, run_begin + offset, bytes});
                                        return;
                                    }
                                    s.cmd.copyBuffer(
                                        view.Handle(), dst,
                                        vk::BufferCopy{.srcOffset = view_offset,
                                                       .dstOffset = run_begin - mirror.begin +
                                                                    offset,
                                                       .size = bytes});
                                });
        }
        bool allowed;
        {
            Native::CpuStackRegistry::Lease lease{Native::CpuStacks()};
            allowed = lease.Allowed(mirror.begin, mirror.end);
            if (allowed) WatchPages(run_begin, run_end - run_begin);
        }
        if (!allowed) {
            s9_publish(); // FEAT-SGT-079 (S9): the runs before this one, as they were recorded
            {
                std::scoped_lock books{write_books_mutex}; // FEAT-SGT-079: not under the lease
                mirror.dirty_pages.insert(mirror.dirty_pages.end(), pages.begin(), pages.end());
                mirror.dirty_any.Set(!mirror.dirty_pages.empty());
            }
            if (map_count) MapPagesSet(MapMirrorDirty, std::vector<VAddr>(pages)); // FEAT-SGT-079
            s.buffers_written = true;
            return false;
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
                if (s9_note) { // FEAT-SGT-079 (S9)
                    s9_note->mirror_copies.push_back({upload, upload_offset, run_begin + offset, bytes});
                    offset += bytes;
                    continue;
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
    s9_publish(); // FEAT-SGT-079 (S9)
    s.buffers_written = true;
    NATIVE_DIAGNOSTIC(stats.mirror_refresh_pages += pages.size());
    return true;
}

void NativeRenderer::MakePendingMirrors() {
    V1EmitScope v1_emit{*this}; // FEAT-SGT-079 (S16): mirror intents, once the map lock is released
    HitReaderCheck(); // FEAT-SGT-079 (HITS): reads the mirrors' used frames
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::MakePendingMirrors}; // DIAG-SGT-023
    {
        std::scoped_lock lock{mirror_queue_mutex};
        if (pending_mirrors.empty()) {
            return;
        }
    }
    if (!Ctx().stream.list) {
        return;
    }
    mirror_promotion_budget.BeginFrame(frame);
    const bool mirror_diag=MirrorDiagnosticEnabled();
    if (!mirror_promotion_budget.Available()) {
        if(mirror_diag)NoteMirrorDiagnostic(MirrorPromotionBudget,~u64{0},~u64{0},~u64{0},~u64{0},unmap_generation.load());
        return; // Later draws still bind the original imported guest ranges.
    }
    Native::LockTime::NoteOrdered(Native::LockTime::OrdPending); // FEAT-SGT-079 (ordered1)
    // FEAT-SGT-079: in a work (the other recorder cannot change the maps then) asked only before
    // the mirror map changes (a cold-mirror eviction or a new mirror), with no lock held there;
    // queueing ranges again does not ask. Outside a work asked here, as before.
    KeepFlush keep_flush{*this}; // FEAT-SGT-079 (KEEPS): the mirrors kept here, at the end
    std::optional<TurnStop> turn_stop;
    if (t_work_depth == 0) turn_stop.emplace(*this, 5);
    std::vector<std::pair<VAddr, VAddr>> pending;
    {
        std::scoped_lock lock{mirror_queue_mutex};
        pending.swap(pending_mirrors);
    }
    if (!pending.empty()) GateNote(GateSite::Mirrors); // FEAT-SGT-079
    // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1): the map changes made below are handed to the
    // counts and the shadow after the loop, with no lock held, in the order they were made.
    MapScope map_use{map_count, MapSetUse, MapShape};
    struct MapMade {
        MapChange change;
        VAddr begin, end;
        bool unfilled;
    };
    std::vector<MapMade> map_made;
    if (map_count) NoteMapChange(MapPendingTaken, 0, 0, pending.size());
    SCOPE_EXIT {
        for (const MapMade& m : map_made) {
            NoteMapChange(m.change, m.begin, m.end);
            if (m.change != MapMirrorMade) {
                MapRangeCleared(MapMirrorDirty, m.begin, m.end);
            } else if (m.unfilled) {
                std::vector<VAddr> pages;
                for (VAddr page = m.begin; page < m.end; page += 4096) pages.push_back(page);
                MapPagesSet(MapMirrorDirty, std::move(pages));
            }
        }
    };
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
        QueueMirrors(ranges.begin(), ranges.end());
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
        MapReadStructure(begin, end); // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1)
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
                !IsDynamic(wide_begin, wide_end, nullptr, nullptr)) {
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
            QueueMirror(ranges[range_index]);
            if (source_outcome == PartOutcome::Busy || warm_queued || budget_denied || !mirror_promotion_budget.Available()) {
                const size_t next = range_index + 1;
                mirror_promotion_resume = source_outcome == PartOutcome::Busy || warm_queued || budget_denied ?
                    ranges[range_index].first : (next < ranges.size() ? ranges[next].first : ranges[0].first);
                QueueMirrors(ranges.begin() + next, ranges.end());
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
            QueueMirrors(ranges.begin() + range_index,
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
            if (!turn_stop) {
                turn_stop.emplace(*this, 5); // FEAT-SGT-079: before the map lock
                if (turn_stop->Changed()) {
                    // FEAT-SGT-079: the other recorder changed the maps meanwhile; the range is
                    // looked at again by a later call.
                    QueueMirror(ranges[range_index]);
                    continue;
                }
            }
            std::unique_lock map_lock{buffer_map_mutex}; // OPT-010
            for (auto it = mirrors.begin(); it != mirrors.end();) {
                if (MirrorUsedBefore(it->second, StampIdleMirror(frame, 120), Native::StampMirrorSweep) && // FEAT-SGT-079 (stamps1)
                    !(it->second.begin < end && it->second.end > begin)) {
                    mirror_bytes -= it->second.end - it->second.begin;
                    ChunkGateChange(it->second.begin, it->second.end); // FEAT-SGT-079
                    if (map_count) map_made.push_back({MapMirrorEvicted, it->second.begin, it->second.end, false});
                    NATIVE_DIAGNOSTIC(++stats.mirrors_evicted);
                    StampBuffers(it->second.begin, it->second.end); // FEAT-SGT-084
                    Native::MemoCountNow(Native::MemoMoveMirrorEvict);
                    buffer_log.Note(it->second.begin, it->second.end, true);
                    std::atomic_thread_fence(std::memory_order_release); // FEAT-SGT-079 (free45): the log before the generation
                    ++buffer_generation;
                    retired_watch_ranges.emplace_back(it->second.begin, it->second.end);
                    NoteOwnedMapChange(); // PERF-GT7-133
                    it = MirrorErase(it); // FEAT-SGT-079 (KEEPS): kept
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
            QueueMirror(ranges[range_index]);
            if (!source_callback || observation == MirrorWorker::Observation::Queued ||
                observation == MirrorWorker::Observation::Pending ||
                observation == MirrorWorker::Observation::Busy ||
                observation == MirrorWorker::Observation::DiscardSize ||
                observation == MirrorWorker::Observation::DiscardGeneration) {
                mirror_promotion_resume = ranges[range_index].first;
                QueueMirrors(ranges.begin() + range_index + 1,
                                       ranges.end());
                break;
            }
            continue;
        }
        // Copies are already recorded; retain their destination on a conflict.
        if (!turn_stop) {
            turn_stop.emplace(*this, 5); // FEAT-SGT-079: before the map lock
            if (turn_stop->Changed()) {
                // FEAT-SGT-079: the other recorder changed the maps meanwhile (the region test
                // and the mirrors taken in are stale): kept as on a conflict, queued again.
                s.keep.push_back(std::move(buffer));
                s.buffers_written = true;
                QueueMirror(ranges[range_index]);
                continue;
            }
        }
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
        const OpenMapChange map_change{*this}; // FEAT-SGT-079: until the mirror is in the maps
        StampBuffers(begin, end); // FEAT-SGT-084 (with the mirrors it takes in, all inside)
        Native::MemoCountNow(Native::MemoMovePromote);
        // FEAT-SGT-079 (free45): noted here, before the generation (it was noted after the mirrors below went).
        buffer_log.Note(begin, end, true); // OPT-010 (PERF-GTS-405: with the mirrors it took in)
        std::atomic_thread_fence(std::memory_order_release); // FEAT-SGT-079 (free45): the log before the generation
        ++buffer_generation; // Only actual map changes invalidate prepared draws.
        ChunkGateChange(begin, end); // FEAT-SGT-079: a mirror takes over the range
        {
            for (auto it = FirstMirror(begin); it != mirrors.end() && it->second.begin < end;) {
                mirror_bytes -= it->second.end - it->second.begin;
                if (map_count) map_made.push_back({MapMirrorReplaced, it->second.begin, it->second.end, false}); // FEAT-SGT-079
                retired_watch_ranges.emplace_back(it->second.begin, it->second.end);
                NoteOwnedMapChange(); // PERF-GT7-133
                it = MirrorErase(it); // freed once the GPU is done with it (KEEPS: kept)
            }
            RebuildMirrorIndex(); // PERF-SGT-046
        }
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
        // FEAT-SGT-079: no books lock (under the map lock): the mirror is not in the map yet.
        const bool unfilled_any = !unfilled.empty();
        Native::LockTime::NoteOrdered(Native::LockTime::OrdMirror); // FEAT-SGT-079 (ordered1)
        const auto made = mirrors.emplace(begin, Mirror{.begin = begin,
                                                        .end = end,
                                                        .buffer = std::move(buffer),
                                                        .dirty_pages = std::move(unfilled),
                                                        .dirty_any = unfilled_any,
                                                        .used_frame = frame});
        // FEAT-SGT-079 (free34): its copies are in this job's list (an unfilled one is filled by a page take).
        if (!unfilled_any) NoteMirrorFilled(made.first->second, 1);
        RebuildMirrorIndex(); // PERF-SGT-046
        if (map_count) map_made.push_back({MapMirrorMade, begin, end, unfilled_any}); // FEAT-SGT-079
        copied = true;
    }
    if (copied) {
        s.buffers_written = true; // the next draw waits for the copies
    }
}

void NativeRenderer::DropMirrorsWritten(VAddr address, u64 size) {
    boost::container::small_vector<std::pair<VAddr, VAddr>, 4> over; // the parts of mirrors it writes
    for (auto it = FirstMirror(address); it != mirrors.end() && it->second.begin < address + size; ++it) {
        over.emplace_back(std::max(address, it->second.begin), std::min(address + size, it->second.end));
    }
    DropMirrors(address, size);
    if (over.empty()) return;
    constexpr u64 Again = 120; // frames
    std::scoped_lock books{write_books_mutex};
    if (written_drops.size() > 4096) written_drops.clear();
    WrittenDrop& drop = written_drops[address >> 16];
    drop.times = drop.times != 0 && frame - drop.frame <= Again ? drop.times + 1 : 1;
    drop.frame = frame;
    if (drop.times < 3) return;
    for (const auto& [begin, end] : over) {
        for (u64 granule = begin >> 16; granule <= (end - 1) >> 16; ++granule) {
            dynamic_granules[granule] = frame; // as one the CPU keeps writing (IsDynamic)
            ++dynamic_strikes[granule];
        }
    }
}

void NativeRenderer::DropMirrors(VAddr address, u64 size, u32 diagnostic_reason) {
    V1EmitScope v1_emit{*this}; // FEAT-SGT-079 (S16): mirror intents, once the map lock is released
    HitReaderCheck(); // FEAT-SGT-079 (HITS): frees mirrors a record may name
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::DropMirrors}; // DIAG-SGT-023
    // FEAT-SGT-079: in a work (the other recorder cannot change the maps then) asked only when a
    // mirror is over the range; the loop below looks again once it is granted. Outside a work
    // asked at once, as before. Before any lock either way.
    if (t_work_depth != 0) {
        const auto first = FirstMirror(address);
        if (first == mirrors.end() || first->second.begin >= address + size) {
            return;
        }
    }
    KeepFlush keep_flush{*this}; // FEAT-SGT-079 (KEEPS): the mirrors kept here, at the end
    TurnStop turn_stop{*this, 2};
    for (auto it = FirstMirror(address); it != mirrors.end() && it->second.begin < address + size;) {
        if(diagnostic_reason!=~u32{0} && MirrorDiagnosticEnabled())
            NoteMirrorDiagnostic(diagnostic_reason,address,address+size,it->second.begin,it->second.end,unmap_generation.load());
        mirror_bytes -= it->second.end - it->second.begin;
        ChunkGateChange(it->second.begin, it->second.end); // FEAT-SGT-079
        if (map_count) { // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1): no lock held here
            NoteMapChange(MapMirrorDropped, it->second.begin, it->second.end);
            MapRangeCleared(MapMirrorDirty, it->second.begin, it->second.end);
        }
        StampBuffers(it->second.begin, it->second.end); // FEAT-SGT-084
        Native::MemoCountNow(Native::MemoMoveMirrorDrop);
        buffer_log.Note(it->second.begin, it->second.end, true); // OPT-010
        std::atomic_thread_fence(std::memory_order_release); // FEAT-SGT-079 (free45): the log before the generation
        ++buffer_generation; // OPT-003
        retired_watch_ranges.emplace_back(it->second.begin, it->second.end);
        std::unique_lock map_lock{buffer_map_mutex};
        NoteOwnedMapChange(); // PERF-GT7-133
        it = MirrorErase(it); // freed once the GPU is done with it (KEEPS: kept)
        RebuildMirrorIndex(); // PERF-SGT-046
    }
}

bool NativeRenderer::PrepareRegionWriteback(WritebackPlan& plan,
    std::span<const std::pair<VAddr, u64>> writes, bool shader) {
    return Native::PrepareWritebackOperation(plan, writes, [&](auto& candidate, const auto& range) {
        candidate.region_generation = TakenInNow(); // FEAT-SGT-079 (S14)
        return PrepareRegionWritebackRange(candidate, std::span{&range, 1}, shader);
    });
}

bool NativeRenderer::PrepareRegionWritebackRange(WritebackPlan& plan,
    std::span<const std::pair<VAddr, u64>> writes, bool shader) {
    plan.shader = shader;
    if (!NativeRegionWritebackEnabled()) return true;
    auto* direct = r.buffer_cache.GetDirectMemory();
    const u64 alignment = r.instance.StorageMinAlignment();
    try {
        for (const auto [address, size] : writes) {
            if (!size) continue;
            if (address > UINT64_MAX - size) return false;
            const VAddr end = address + size;
            // FEAT-SGT-079 (S13): as the walk before (no lookup counted), from the view in a job.
            for (auto it = RegionsFrom(address, end, false); it.More(); it.Next()) {
                Region& region = *it;
                const VAddr from = std::max(address, region.begin), to = std::min(end, region.end);
                if (from >= to) continue;
                if (map_count) MapReadPages(MapCpuPages, from, to, MapShape); // FEAT-SGT-079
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
                    const bool recent = known != region.cpu_pages->end() && frame >= known->second &&
                                        frame - known->second <= 600;
                    const bool listed = NativeInplaceWritebackEnabled() &&
                        std::ranges::any_of(NativeInplaceRanges(), [&](const auto& range) {
                            return page < range.second && range.first < page + 4096 &&
                                   from < range.second && range.first < to;
                        });
                    if (!recent && !listed) continue;
                    if (shader && Native::WritebackPageAlreadyPlanned(plan.parts, region.begin, page)) continue;
                    const auto forget = [&] {
                        if (recent && std::ranges::find(plan.forget_pages, std::pair{region.begin, page}) == plan.forget_pages.end())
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
        std::erase_if(plan.forget_pages, [&](const auto& page) {
            return Native::WritebackPageAlreadyPlanned(plan.parts, page.first, page.second);
        });
        Native::ReserveAdditional(Ctx().stream.writeback_plan_leases, 2);
        Native::ReserveAdditional(Ctx().stream.pooled_snapshots, plan.before.size());
        std::unordered_set<VAddr> pending_nodes;
        for (const auto& part : plan.parts) {
            Region* found = RegionAt(part.region_begin); // FEAT-SGT-079 (S13)
            if (!found || found->buffer.get() != part.region_buffer) return false;
            auto& gpu_pages = *found->gpu_pages;
            const auto needed = gpu_pages.size() + plan.parts.size();
            if (needed > gpu_pages.bucket_count() * gpu_pages.max_load_factor())
                gpu_pages.reserve(std::max(needed, gpu_pages.size() * 2 + 8));
            const bool already_planned = std::ranges::any_of(plan.marks, [&](const auto& mark) {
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
    if (plan.region_generation != TakenInNow()) return false; // FEAT-SGT-079 (S14)
    for (const auto& part : plan.parts) {
        const Region* found = RegionAt(part.region_begin); // FEAT-SGT-079 (S13)
        if (!found || found->buffer.get() != part.region_buffer) return false;
    }
    for (const auto [base, page] : plan.forget_pages) {
        const Region* found = RegionAt(base); // FEAT-SGT-079 (S13)
        if (!found || page < found->begin || page >= found->end) return false;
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
        std::vector<VAddr> map_forgot; // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1)
        {
            std::scoped_lock lock{region_dirty_mutex};
            Native::ForgetWritebackPages(plan.forget_pages, [&](const auto& entry) {
                const auto [base, page] = entry;
                if (Region* found = RegionAt(base)) { // FEAT-SGT-079 (S13)
                    if (found->cpu_pages->erase(page) != 0 && map_count) map_forgot.push_back(page);
                }
                cpu_recent_pages.erase(page);
            });
        }
        if (map_count) MapPagesCleared(MapCpuPages, std::move(map_forgot));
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
    NoteOrder(OrderWriteback, 0); // FEAT-SGT-079 (free13)
    Stream& s = Begin();
    RetainRegionPlan(owner);
    GlobalBarrier();
    std::vector<VAddr> map_marked; // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1)
    for (auto& mark : plan.marks) {
        Region* found = RegionAt(mark.region_begin); // FEAT-SGT-079 (S13)
        if (!found) UNREACHABLE_MSG("native writeback region changed after preflight");
        const VAddr map_page = map_count && !mark.node.empty() ? mark.node.value() : 0;
        if (found->gpu_pages->insert(std::move(mark.node)).inserted && map_count) {
            map_marked.push_back(map_page);
        }
    }
    if (map_count) MapPagesSet(MapGpuPages, std::move(map_marked));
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
            Region* found = RegionAt(page.region_begin); // FEAT-SGT-079 (S13)
            if (!found || found->buffer.get() != page.region_buffer)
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
    // FEAT-SGT-079 (downstream): with the context whose list carries its copies.
    (Downstream() ? Ctx().cpu_writebacks : cpu_writebacks).push_back(std::move(batch));
}

void NativeRenderer::QueueCpuWritebacks(u64 tick, bool fence) {
    if (fence && CpuWriteback()) AmdGpu::DrawPipe::TakeTurn(); // FEAT-SGT-079: every earlier job's, below
    std::vector<CpuWritebackBatch> batches;
    {
        std::scoped_lock lock{cpu_writeback_mutex};
        if (Downstream()) {
            // FEAT-SGT-079 (downstream): a list's end takes its own context's; a fence also takes
            // what another context still holds (its results reach guest memory before the game
            // sees the fence), counted: none in turn.
            RecordContext& own = Ctx();
            batches.swap(own.cpu_writebacks);
            for (u32 o = 0; o < DownstreamOwners; ++o) {
                RecordContext* c = OwnContext(o);
                if (!c || c == &own || c->cpu_writebacks.empty()) continue;
                downstream_books.writebacks_other.fetch_add(1, std::memory_order_relaxed);
                if (!fence) continue;
                for (auto& batch : c->cpu_writebacks) batches.push_back(std::move(batch));
                c->cpu_writebacks.clear();
            }
            for (auto& batch : cpu_writebacks) batches.push_back(std::move(batch)); // from before
            cpu_writebacks.clear();
        } else {
            if (cpu_writebacks.empty()) return;
            batches.swap(cpu_writebacks);
        }
    }
    if (batches.empty()) return;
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

// PERF-SGT-473: about 0.6 ms of the recorder's frame in GT7's Tokyo cockpit replay, for dispatches
// mostly, and less than a third of it copying. Now its lists are kept from one call to the next; a page is
// looked up only in tables that hold something, and once in each; imports are planned and kept only for
// pages copied from them; and a page is read, compared and copied in one go, one page of the CPU's
// cache for all, with only the bytes the GPU copies written to upload memory. SHADGT_LEAN=0: as before.
void NativeRenderer::RefreshRegion(Region& region, VAddr address, u64 size) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::RefreshRegion}; // DIAG-SGT-023
    // FEAT-SGT-079: a request here or in the write sort that gave "go" or waited let the other
    // recorder run: the region is found again by its start (not read) before it is used.
    const VAddr region_key = region.begin, region_end = region.end;
    const u32 disturbed_before = t_stop_disturbed;
    const auto region_gone = [&] {
        const Region* found = RegionAt(region_key); // FEAT-SGT-079 (S13)
        return !found || found != &region || found->end != region_end;
    };
    SortRegionWrites();
    if (t_stop_disturbed != disturbed_before && region_gone()) {
        return;
    }
    if (Native::LockTime::Free37TakeOn() && size != 0) Free37Retake(region, address, size); // FEAT-SGT-079 (free37)
    // FEAT-SGT-079 (free29): `flush_current_any` is the whole region's too, and a picture flushed every frame keeps
    // marks held in it (free25e's slow windows: 132 pages held at every report, ~3 uses a frame dropping some, against
    // 1,193 "region refresh work" takes a frame). A use whose own range holds none has nothing to drop: in a free
    // stretch it goes on without `mutex` (the test under region_dirty_mutex, as FlushCurrentUse's own).
    const bool free29 = Native::LockTime::Free29On() && Native::LockTime::FreeStretchNow();
    const auto held_in = [&](VAddr from, VAddr to) {
        std::scoped_lock lock{region_dirty_mutex};
        const auto it = flush_current_pages.lower_bound(Common::AlignDown(from, 4096));
        return it != flush_current_pages.end() && *it < to;
    };
    if (!region.dirty_any.Any() || size == 0) { // FEAT-SGT-079: the per-bind test, with no lock
        if (map_count && size != 0) MapReadPages(MapRegionDirty, address, address + size, MapValue); // FEAT-SGT-079
        if (size != 0 && region.flush_current_any.Any()) { // PERF-GT7-262: held marks there go
            if (free29) { // FEAT-SGT-079 (free29)
                if (!held_in(std::max(address, region.begin), std::min(region.end, address + size))) {
                    Native::LockTime::Count(Native::LockTime::g_free_phase.held_free);
                    return;
                }
                Native::LockTime::Count(Native::LockTime::g_free_phase.held_in_range);
            }
            Native::LockTime::NoteFreeRead(Native::LockTime::FreeRegionWork); // FEAT-SGT-079 (free2)
            FlushCurrentUse(region, Common::AlignDown(std::max(address, region.begin), 4096),
                            std::min(region.end, address + size));
        }
        return;
    }
    // FEAT-SGT-079 (free28): `dirty_any` is the whole region's: while any of its pages is due (outside this use's
    // range too) every use of the region took `mutex` here (free25e's steady FREE=3 run: from about a minute in,
    // 1,192-1,276 a frame, three free draws in four, 16.7 -> 24-27 ms a frame, with a few region tickets a frame:
    // nearly every take found nothing due in its range). A draw without `mutex` looks at its own range first, under the
    // books' lock (every writer of the dirty list holds it): nothing due there, it goes on without `mutex` (the S9
    // use is noted into its own list, as before). Pages due, held marks or a commit queue: as before.
    const VAddr use_begin = Common::AlignDown(std::max(address, region.begin), 4096);
    const VAddr use_end = std::min(region.end, address + size);
    if (Native::LockTime::Free28On() && Native::LockTime::FreeStretchNow() && !Ctx().commit.queueing &&
        (!region.flush_current_any.Any() || (free29 && !held_in(use_begin, use_end)))) { // free29: none held in range
        bool due = false;
        {
            std::scoped_lock books{write_books_mutex};
            auto& dirty = region.dirty_pages;
            if (!region.dirty_sorted) {
                std::ranges::sort(dirty);
                dirty.erase(std::unique(dirty.begin(), dirty.end()), dirty.end());
                region.dirty_sorted = true;
            }
            const auto first = std::lower_bound(dirty.begin(), dirty.end(), use_begin);
            due = first != dirty.end() && *first < use_end;
        }
        if (!due) {
            if (map_count) MapReadPages(MapRegionDirty, use_begin, use_end, MapValue); // FEAT-SGT-079
            S9Use(false, use_begin, use_end); // FEAT-SGT-079 (S9): into this recorder's own list
            Native::LockTime::Count(Native::LockTime::g_free_phase.region_free);
            return;
        }
        Native::LockTime::Count(Native::LockTime::g_free_phase.region_due);
    }
    Native::LockTime::NoteFreeRead(Native::LockTime::FreeRegionWork); // FEAT-SGT-079 (free2)
    if (QueueCommit(CommitKind::RefreshRegion, &region, address, size)) {
        return; // PERF-SGT-062: copied at the commit (the pages stay dirty until then)
    }
    // Regions survive scene changes and may hold unrelated allocations. Refresh only the
    // pages this operation uses; the rest stay pending, with their original CPU snapshots,
    // until a later operation uses them. GPU-written bytes still come from the region.
    const VAddr begin = Common::AlignDown(std::max(address, region.begin), 4096);
    const VAddr end = std::min(region.end, address + size);
    // FEAT-SGT-079: the list is sorted and its pages in range found under the books' lock. The
    // copies are recorded with the other recorder at rest: the stop is asked (with no lock held)
    // only when there are pages in range, and they are looked at again once it is granted.
    auto* direct = r.buffer_cache.GetDirectMemory();
    // (Imports refused: as before. The sequencer's tickets and the churn count need whole pages.)
    const bool lean = Common::LeanOn() && direct && !direct->ImportsRefused() && !map_count && !ChurnOn();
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
    size_t sorted_size = 0;
    const auto pages_in_range = [&](bool take) {
        std::scoped_lock books{write_books_mutex};
        auto& dirty = region.dirty_pages;
        if (!region.dirty_sorted) {
            std::ranges::sort(dirty);
            dirty.erase(std::unique(dirty.begin(), dirty.end()), dirty.end());
            region.dirty_sorted = true;
        }
        const auto first = std::lower_bound(dirty.begin(), dirty.end(), begin);
        const auto last = std::lower_bound(first, dirty.end(), end);
        if (take) {
            pages.assign(first, last);
            sorted_size = dirty.size();
        }
        return first != last;
    };
    if (!pages_in_range(false)) {
        if (map_count) MapReadPages(MapRegionDirty, begin, end, MapValue); // FEAT-SGT-079
        S9Use(false, begin, end); // FEAT-SGT-079 (S9): checked against the sequencer's book
        if (region.flush_current_any.Any()) FlushCurrentUse(region, begin, end); // PERF-GT7-262
        return;
    }
    TurnStop turn_stop{*this, 7};
    if (turn_stop.Disturbed() && region_gone()) {
        return; // FEAT-SGT-079: freed or replaced while this one gave "go" or waited
    }
    if (!pages_in_range(true)) {
        if (map_count) MapReadPages(MapRegionDirty, begin, end, MapValue); // FEAT-SGT-079
        S9Use(false, begin, end); // FEAT-SGT-079 (S9)
        if (region.flush_current_any.Any()) FlushCurrentUse(region, begin, end); // PERF-GT7-262
        return;
    }
    LeanTimer lean_timer{&Native::DrawTicks::refreshes, Native::MemoLeanRefreshTicks}; // PERF-SGT-472
    Native::MemoCount(Native::MemoLeanRefreshes);
    Native::MemoCount(Native::MemoLeanRefreshPages, pages.size());
    GateNote(GateSite::RegionPages); // FEAT-SGT-079
    NoteRegionTaken(region); // FEAT-SGT-079 (free35): counted at a lower job's bind
    // PERF-GT7-262 (SHADGT_FLUSH_REGION_CURRENT): the held marks of the pages taken are filed
    // (their whole-page downloads) before anything below reads downloaded_ranges or the map.
    if (FlushCurrentMode() != 0) FlushCurrentFile(region, begin, end, pages);
    // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1): the take, counted, and noted for the sequencer's
    // shadow with the order-free facts of each page and the copy kind recorded.
    std::unique_ptr<MapTakeNote> map_take;
    MapWorkClock map_clock;
    if (map_count) {
        MapReadPages(MapRegionDirty, begin, end, MapShape);
        map_take = std::make_unique<MapTakeNote>();
        map_take->take_seq = MapSeq();
        map_take->begin = begin;
        map_take->end = end;
        map_take->limit = region.end;
        map_take->frame = frame;
        map_take->pages = pages;
        for (const VAddr page : pages) {
            MapStampPage(MapRegionDirty, page, true);
            map_clock.bytes += std::min<u64>(4096, region.end - page);
        }
        MapCountMarks(MapRegionDirty, false, pages.size());
        MapStartWork(map_clock, false, pages.size());
    }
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
        // PERF-SGT-473: only a remapped page is copied from its import.
        if (!plan.download_only && (!lean || plan.remapped)) {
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
    // FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=9, S9): a page ticket. This recorder does the
    // order-free work as before (claims the pages, re-arms, reads the bytes, finds the runs, plans
    // the imports, keeps the live books as the shadow) but records no copy: the sequencer copies
    // at the slot left where the copies were, from its own books (vk_rasterizer_native_map.cpp).
    const bool s9 = map_take && S9Here();
    if (map_take && !s9 && S9()) S9Left(false, 0); // no owner's ring replays this list
    if (s9) map_take->data.resize(pages.size());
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
    // PERF-SGT-473: read here to find out, before anything is taken off the lists below, that they can
    // be: one byte of a page tells. Each is read whole only where it is compared and copied, after
    // it is watched again.
    std::unique_ptr<u8[]> cpu_copy; // S9: into the ticket
    if (!lean) cpu_copy = std::make_unique_for_overwrite<u8[]>(pages.size() * 4096);
    alignas(64) std::array<u8, 4096> page_copy;
    for (size_t i = 0; i < pages.size(); ++i) {
        if (refresh[i].remapped && !refresh[i].cpu_whole) continue;
        const u64 bytes = std::min<u64>(4096, region.end - pages[i]);
        if (!Core::RytyMemory::GuardedCopy(lean ? page_copy.data() : cpu_copy.get() + i * 4096,
                reinterpret_cast<const void*>(pages[i]), lean ? 1 : bytes)) {
            if (refresh[i].remapped) { // FIX-SGT-254: a remapped page nothing can read: zeros
                std::memset(cpu_copy.get() + i * 4096, 0, bytes); // (never lean)
                continue;
            }
            UNREACHABLE_MSG("native region refresh cannot safely read guest page");
            return;
        }
    }
    const vk::Buffer dst{Handle<VkBuffer_T>(region.buffer->NativeHandle())};
    // The selected dirty pages are already sorted and unique. Detach their old snapshots
    // before rearming protection: a write fault after that must save a new snapshot for the
    // next refresh, rather than have its snapshot consumed by this one.
    u64 snapshots_before = 0;
    if (map_take) { // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1): the downloads read and consumed here
        map_take->consume_seq = MapSeq();
        for (const VAddr page : pages) MapReadPages(MapDownloads, page, page + 1, MapShape);
    }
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
                refresh[i].before = std::move(it->second);
                page_snapshots.erase(it);
            }
            refresh[i].opened_ahead = look_ahead && ahead_pages.erase(pages[i]) != 0;
            if (refresh[i].remapped) remapped_pages.erase(pages[i]);
            if (refresh[i].listed) downloaded_ranges.erase(pages[i]); // (the same as in the plan)
        }
    }
    {
        // FEAT-SGT-079: the pages taken leave the list, found again under the lock (pages added
        // since stay: they lie past the sorted_size entries that were sorted).
        std::scoped_lock books{write_books_mutex};
        auto& dirty = region.dirty_pages;
        const auto sorted_end =
            region.dirty_sorted ? dirty.end()
                                : dirty.begin() + std::ptrdiff_t(std::min(sorted_size, dirty.size()));
        const auto first = std::lower_bound(dirty.begin(), sorted_end, begin);
        dirty.erase(first, std::lower_bound(first, sorted_end, end));
        region.dirty_any.Set(!dirty.empty());

        if (region.made_job != 0 && Native::LockTime::Free36On()) { // FEAT-SGT-079 (free36): see MakeRegion
            if (!region.taken_since_make) region.taken_since_make = std::make_unique<std::unordered_set<VAddr>>();
            for (const VAddr page : pages) {
                if (page >= region.begin && page < region.end) region.taken_since_make->insert(page);
            }
        }
        if (dedup_download_pages) region.recent_downloads = {};
    }
    if (map_take) { // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1)
        u64 consumed = 0;
        for (size_t i = 0; i < pages.size(); ++i) {
            if (refresh[i].downloads.empty()) continue;
            MapStampPage(MapDownloads, pages[i], true);
            ++consumed;
        }
        MapCountMarks(MapDownloads, false, consumed);
    }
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
        if (!Core::RytyMemory::GuardedCopy(cpu_copy.get() + i * 4096,
                reinterpret_cast<const void*>(pages[i]), bytes)) {
            if (refresh[i].remapped) { // FIX-SGT-254: as above
                std::memset(cpu_copy.get() + i * 4096, 0, bytes);
            } else {
                UNREACHABLE_MSG("native region refresh cannot safely read guest page");
                return;
            }
        }
        if (!refresh[i].download_only)
            std::memcpy(refresh[i].mapped, cpu_copy.get() + i * 4096, bytes); // PERF-GTS-390
    }
    Native::LockTime::NoteOrdered(Native::LockTime::OrdTake); // FEAT-SGT-079 (ordered1)
    if (ChurnOn()) [[unlikely]] { // FEAT-SGT-079 (SHADGT_RECORDER_B_CHURN=1): counted only
        std::vector<u8> churn_facts(pages.size());
        for (size_t i = 0; i < pages.size(); ++i) {
            churn_facts[i] = u8((refresh[i].downloads.empty() ? 0 : ChurnDownloads) |
                                (refresh[i].remapped ? ChurnRemapped : 0) |
                                (refresh[i].opened_ahead ? ChurnAhead : 0) | (refresh[i].before ? ChurnSnapshot : 0) |
                                (refresh[i].download_only ? ChurnWholeDownload : 0));
        }
        ChurnRegionTake(region.begin, region.end, pages, churn_facts, cpu_copy.get());
    }
    for (size_t i = 0; i < pages.size(); ++i) {
        for (auto& part : refresh[i].whole) s.imported_view_leases.push_back(std::move(part.lease));
        for (auto& group : refresh[i].download_parts)
            for (auto& part : group) s.imported_view_leases.push_back(std::move(part.lease));
    }
    GlobalBarrier();
    s.buffers_written = true;
    // One protection operation per contiguous run, instead of one per dirty page. All pages
    // are watched before comparing guest bytes, so writes racing with the comparison still
    // fault and remain pending for the next use.
    const auto copy_imported = [&](VAddr from, const auto& parts) {
        if (s9) return; // FEAT-SGT-079 (S9): the sequencer copies them
        for (const auto& part : parts)
            s.cmd.copyBuffer(part.buffer, dst,
                vk::BufferCopy{.srcOffset = part.view_offset,
                               .dstOffset = from - region.begin + part.range_offset,
                               .size = part.size});
    };
    const u8* now = nullptr; // the page's bytes (PERF-GTS-390: not the upload memory)
    const auto copy_snapshot = [&](size_t index, VAddr from, u64 bytes) {
        if (s9) { // FEAT-SGT-079 (S9): the run, for the ticket (kept for the changed-runs kind)
            map_take->data[index].runs.emplace_back(u16(from - pages[index]), u16(bytes));
            return;
        }
        if (refresh[index].download_only) {
            return;
        }
        // The CPU can rewrite/reuse the imported guest pages before a queued
        // copy executes. Upload exactly the bytes compared below from storage
        // retained by this stream until GPU completion, not from the live pages.
        const u64 offset = from - pages[index];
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
    // FEAT-SGT-079 (free37): the pages this take copied whole from guest memory (no GPU downloads over them), for lower
    // jobs' uses (Free37Retake); pages copied by changed runs, by imported parts or not at all are only counted (a whole
    // copy by a lower job could overwrite GPU bytes those keep).
    const u64 free37_taker = Native::LockTime::Free37TakeOn() ? ClearedMetaJob() : 0;
    std::vector<VAddr> free37_whole;
    u64 free37_partial = 0;
    std::array<u64, 4> free39_kinds{}; // FEAT-SGT-079 (free39): not whole by copy kind 2, 3, 4 (downloads), 5
    const auto free37_note = [&](VAddr page, bool whole, u32 kind = 0) {
        if (free37_taker == 0) return;
        if (whole) free37_whole.push_back(page);
        else ++free37_partial, ++free39_kinds[kind];
    };
    // FEAT-SGT-079 (free40): the pages this take copied by changed runs, with the pieces copied (Free37Retake).
    const bool free40_runs = free37_taker != 0 && Native::LockTime::Free40RunsOn();
    std::vector<std::pair<VAddr, std::array<u64, 4>>> free40_run_pages;
    if (map_take) { // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1): the copy kinds are decided below
        map_take->decide_seq = MapSeq();
        map_take->facts.resize(pages.size());
        map_take->kinds.resize(pages.size());
        map_take->live_kinds.resize(pages.size());
    }
    for (size_t i = 0; i < pages.size(); ++i) {
        const VAddr page = pages[i];
        if (page < region.begin || page >= region.end) {
            continue;
        }
        if (map_take) { // FEAT-SGT-079: the G books read for this page's copy kind
            MapReadPages(MapCpuPages, page, page + 1, MapShape);
            MapReadPages(MapGpuPages, page, page + 1, MapShape);
        }
        const auto recent = region.cpu_pages->find(page);
        const bool was_recent = recent != region.cpu_pages->end() && frame >= recent->second &&
                                frame - recent->second <= 600;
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
        // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1): the page's order-free facts, the kind the model
        // gives on the live books, and (map_kind) the kind each branch below records.
        const auto map_kind = [&](u8 base) {
            if (!map_take) return;
            map_take->kinds[i] = u8(base | (base != 1 && !refresh[i].downloads.empty() && !refresh[i].cpu_whole ? 8 : 0) |
                                    (base != 1 && refresh[i].download_only ? 16 : 0));
        };
        if (map_take) {
            using N = MapTakeNote;
            if (gpu_wrote) MapStampPage(MapGpuPages, page, true);
            MapCountMarks(MapGpuPages, false, gpu_wrote ? 1 : 0);
            map_take->flags = u8((force_whole ? N::ForceWhole : 0) | (compare_all ? N::CompareAll : 0) |
                                 (NativeRegionWritebackEnabled() ? N::Writeback : 0) |
                                 (reuse_full_download ? N::ReuseDownload : 0));
            map_take->facts[i] = u8((refresh[i].remapped ? N::Remapped : 0) | (refresh[i].cpu_whole ? N::CpuWhole : 0) |
                                    (refresh[i].opened_ahead ? N::OpenedAhead : 0) | (before ? N::Before : 0));
            map_take->live_kinds[i] = MapCopyKind(map_take->facts[i], map_take->flags, was_recent, gpu_wrote,
                                                  refresh[i].downloads, page, page_bytes);
        }
        if (!refresh[i].remapped && !refresh[i].opened_ahead && (refresh[i].downloads.empty() || before)) {
            note_cpu_write();
            if (map_take) { // FEAT-SGT-079
                MapStampPage(MapCpuPages, page, !was_recent);
                MapCountMarks(MapCpuPages, true, 1);
            }
        }
        const auto copy_downloads = [&] {
            if (plan.downloads.empty() || plan.cpu_whole) return; // FIX-SGT-254: none planned
            download_pages.push_back(i); // PERF-SGT-446: copied after the loop
        };
        if (plan.remapped && !plan.cpu_whole) { copy_imported(page, plan.whole); copy_downloads(); map_kind(2); free37_note(page, false, 0); continue; }
        if (!plan.remapped && plan.opened_ahead && !was_recent && !before) { copy_downloads(); map_kind(3); free37_note(page, false, 1); continue; }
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
        if (plan.remapped) { copy_snapshot(i, page, page_bytes); map_kind(1); free37_note(page, true); continue; }
        if (force_whole || !before || (NativeRegionWritebackEnabled() && !plan.opened_ahead &&
                                      (!was_recent || (!gpu_wrote && !compare_all)))) {
            copy_snapshot(i, page, page_bytes);
            copy_downloads();
            map_kind(4);
            free37_note(page, plan.downloads.empty() || refresh[i].cpu_whole, 2); // FEAT-SGT-079 (free37)
            continue;
        }
        // The runs of 16-byte pieces the CPU changed (gaps under 64 bytes joined).
        constexpr u64 Piece = 16;
        u64 run_begin = 0, run_end = 0, changed = 0;
        bool in_run = false;
        std::array<u64, 4> run_mask{}; // FEAT-SGT-079 (free40): the 16-byte pieces copied
        const auto copy_run = [&](u64 from, u64 to) {
            copy_snapshot(i, page + from, to - from);
            changed += to - from;
            if (!free40_runs) return;
            for (u64 piece = from / Piece; piece < (to + Piece - 1) / Piece && piece < 256; ++piece) {
                run_mask[piece / 64] |= u64{1} << (piece % 64);
            }
        };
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
            if (in_run) copy_run(run_begin, run_end);
            in_run = true;
            run_begin = at;
            run_end = at + n;
        }
        if (in_run) copy_run(run_begin, run_end);
        if (changed) note_cpu_write();
        // FEAT-SGT-079 (free40): not with GPU downloads over the page (a lower job's copy could cover them).
        if (free40_runs && changed && refresh[i].downloads.empty()) free40_run_pages.emplace_back(page, run_mask);
        copy_downloads();
        map_kind(5); // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1)
        free37_note(page, false, 3); // FEAT-SGT-079 (free37)
        if (map_take && changed) {
            map_take->facts[i] |= MapTakeNote::Changed;
            MapStampPage(MapCpuPages, page, !was_recent);
            MapCountMarks(MapCpuPages, true, 1);
        }
        NATIVE_DIAGNOSTIC(++stats.region_partial_pages);
        NATIVE_DIAGNOSTIC(stats.region_partial_bytes += changed);
    }
    if (free37_taker != 0 && (!free37_whole.empty() || !free40_run_pages.empty())) { // FEAT-SGT-079 (free37): see free37_note
        std::scoped_lock books{write_books_mutex};
        if (!region.take_jobs) region.take_jobs = std::make_unique<std::unordered_map<VAddr, u64>>();
        for (const VAddr page : free37_whole) {
            u64& taken = (*region.take_jobs)[page];
            taken = std::max(taken, free37_taker);
        }
        if (!free40_run_pages.empty() && !region.take_runs) {
            region.take_runs = std::make_unique<std::unordered_map<VAddr, std::pair<u64, std::array<u64, 4>>>>();
        }
        for (const auto& [page, mask] : free40_run_pages) { // FEAT-SGT-079 (free40): the highest job's pieces
            auto& [taken, pieces] = (*region.take_runs)[page];
            if (free37_taker > taken) taken = free37_taker, pieces = mask;
            else if (free37_taker == taken) for (u32 w = 0; w < 4; ++w) pieces[w] |= mask[w];
        }
        std::atomic_ref<u64> taken{region.take_job};
        u64 seen = taken.load(std::memory_order_relaxed);
        while (seen < free37_taker && !taken.compare_exchange_weak(seen, free37_taker, std::memory_order_relaxed)) {
        }
    }
    if (free37_partial != 0 && Native::LockTime::Timed()) {
        free37_counts[7].fetch_add(free37_partial, std::memory_order_relaxed);
        for (u32 k = 0; k < 4; ++k) free39_not_whole[k].fetch_add(free39_kinds[k], std::memory_order_relaxed);
    }
    if (!download_pages.empty() && !s9) {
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
    if (s9) { // FEAT-SGT-079 (S9): the ticket: what the sequencer copies from, then the slot
        map_take->dst = dst;
        map_take->base = region.begin;
        map_take->bytes_read = map_clock.bytes;
        for (size_t i = 0; i < pages.size(); ++i) {
            auto& d = map_take->data[i];
            d.upload = refresh[i].upload;
            d.upload_offset = refresh[i].upload_offset;
            for (const auto& part : refresh[i].whole) {
                d.whole.push_back({part.buffer, part.view_offset, pages[i] + part.range_offset, part.size});
            }
            d.downloads = refresh[i].downloads;
            for (size_t n = 0; n < refresh[i].download_parts.size() && n < refresh[i].downloads.size(); ++n) {
                auto& group = d.download_copies.emplace_back();
                for (const auto& part : refresh[i].download_parts[n]) {
                    group.push_back({part.buffer, part.view_offset, refresh[i].downloads[n].first + part.range_offset, part.size});
                }
            }
            d.runs_known = (map_take->kinds[i] & 7) == 5;
            if (!d.runs_known) d.runs.clear();
        }
        map_take->bytes = std::move(cpu_copy);
        map_take->before.resize(pages.size());
        for (size_t i = 0; i < pages.size(); ++i) map_take->before[i] = std::move(refresh[i].before);
        S9Slot(s, std::move(map_take), map_clock.start);
    } else if (map_take) {
        MapTakeDone(std::move(map_take)); // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1)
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
