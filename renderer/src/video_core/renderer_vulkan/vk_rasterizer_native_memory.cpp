// REFACTOR-SGT-308: NativeRenderer's DMA, mappings, page watches and CPU writes, moved from vk_rasterizer_native.cpp.
#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"
#include "ryty_gpu/native/page_key_erase.h"

namespace Vulkan {


void NativeRenderer::FillBuffer(VAddr address, u32 num_bytes, u32 value, bool is_gds) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::FillCopyWrite}; // DIAG-SGT-023
    Native::LockTime::NoteJobKind(Native::LockTime::JobFill); // FEAT-SGT-079 (ordered1)
    if (!is_gds) {
        NoteProgramTextureWrite(address, num_bytes, "fill"); // DIAG-185 (diagnosis)
        NoteHistory(address, num_bytes, 4, value);           // DIAG-187 (diagnosis)
    }
    if (DiagFrame() && !is_gds && address <= DiagWritesAt() &&
        DiagWritesAt() < address + num_bytes) {
        ++diag_lines;
        LOG_WARNING(Render_Vulkan, "DIAG-178: frame {} fill {:#x}+{:#x} with {:#x}", frame,
                    address, num_bytes, value);
    }
    if (num_bytes == 0) {
        return;
    }
    YieldToMappingChanges(); // PERF-GTS-368
    Native::LockTime::Lock lock{mutex, Native::LockTime::SiteFill}; // FEAT-SGT-079 (LOCKTIME)
    if (!is_gds) {
        SyncUiRange(address, num_bytes, false);
    }
    Stream& s = Begin();
    if (is_gds) {
        GlobalBarrier();
        CmdBuf{s.cmd}.fillBuffer(vk::Buffer{Handle<VkBuffer_T>(gds->NativeHandle())}, address,
                                 std::min<u64>(num_bytes, gds->Size() - address), value);
        s.buffers_written = true;
        ++s.commands;
        return;
    }
    const bool meta = KnownMeta(address);
    if (r.FrameDumpActive()) {
        r.FrameDumpEvent(fmt::format("fill {:#x}+{:#x} = {:#x}{}", address, num_bytes, value,
                                     meta ? " (metadata clear)" : "")); // NAT-117
    }
    NATIVE_DIAGNOSTIC(++stats.fills);
    WritebacksBefore(address, num_bytes);
    SendWritebacksDue();                  // FIX-GT7-040
    const auto found = GuestBuffer(address, num_bytes, true);
    // FIX-SGT-042: written in place (a listed range) while a region covers it.
    const bool in_place = found && Ctx().last_bound == Bound::InPlace && !InPlaceDmaWritebackKept() &&
                          RegionOver(address, num_bytes) != nullptr;
    WritebackPlan candidate;
    const std::pair<VAddr, u64> written{address, num_bytes};
    if (!in_place && !PrepareRegionWriteback(candidate, std::span{&written, 1}, false)) {
        ASSERT_MSG(false, "native region writeback preflight failed before fill");
        return;
    }
    std::shared_ptr<WritebackPlan> writeback;
    if (!candidate.parts.empty() || !candidate.forget_pages.empty() || candidate.skipped_listed)
        writeback = std::make_shared<WritebackPlan>(std::move(candidate));
    if (found) {
        GlobalBarrier();
        if (writeback) {
            try { Native::ReserveAdditional(s.writeback_plan_leases, 2); }
            catch (...) { UNREACHABLE_MSG("native fill writeback retention allocation failed"); }
        }
        if (writeback) ApplyRegionWritebackFallback(*writeback);
        RetainRegionPlan(writeback);
        CmdBuf{s.cmd}.fillBuffer(found->first, found->second, num_bytes, value);
        if (in_place) { // FIX-SGT-042: the regions over it get the value too
            NoteInPlaceDma(address, num_bytes, "fill");
            for (auto it = RegionsFrom(address, address + num_bytes); it.More(); it.Next()) { // FEAT-SGT-079 (S13)
                const VAddr begin = std::max<VAddr>(address, it->begin);
                const VAddr end = std::min<VAddr>(address + num_bytes, it->end);
                if (begin < end) {
                    CmdBuf{s.cmd}.fillBuffer(
                        vk::Buffer{Handle<VkBuffer_T>(it->buffer->NativeHandle())},
                        begin - it->begin, end - begin, value);
                }
            }
        }
        s.buffers_written = true;
        ++s.commands;
    } else {
        if (RegionOver(address, num_bytes)) return;
        // Not GPU-visible as one range: written now (before the GPU runs what precedes it).
        if (r.memory->IsValidMapping(address, num_bytes)) {
            std::fill_n(reinterpret_cast<u32*>(address), num_bytes / 4, value);
        }
    }
    if (meta) {
        NoteClearedMeta(address); // a CMASK/HTILE cleared by the CP (FEAT-SGT-079 free6: own lock)
        ++Ctx().image_epoch;                // FEAT-SGT-089
        NATIVE_DIAGNOSTIC(++stats.meta_clears);
    }
    RecordRegionWriteback(writeback);
    const std::array<u32, 2> pattern{value, value};
    GpuWrote(address, num_bytes, &pattern, true); // NAT-119/120
}

void NativeRenderer::CopyBuffer(VAddr dst, VAddr src, u32 num_bytes, bool dst_gds, bool src_gds) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::FillCopyWrite}; // DIAG-SGT-023
    Native::LockTime::NoteJobKind(Native::LockTime::JobFill); // FEAT-SGT-079 (ordered1)
    if (!dst_gds) {
        NoteProgramTextureWrite(dst, num_bytes, "copy"); // DIAG-185 (diagnosis)
        NoteHistory(dst, num_bytes, 5, src_gds ? 0 : src); // DIAG-187 (diagnosis)
    }
    if (DiagFrame() && !dst_gds && dst <= DiagWritesAt() && DiagWritesAt() < dst + num_bytes) {
        ++diag_lines;
        LOG_WARNING(Render_Vulkan, "DIAG-178: frame {} copy {:#x}+{:#x} from {:#x}", frame, dst,
                    num_bytes, src);
    }
    if (num_bytes == 0) {
        return;
    }
    YieldToMappingChanges(); // PERF-GTS-368
    Native::LockTime::Lock lock{mutex, Native::LockTime::SiteFill}; // FEAT-SGT-079 (LOCKTIME)
    if (!src_gds) {
        SyncUiRange(src, num_bytes, true);
    }
    if (!dst_gds) {
        SyncUiRange(dst, num_bytes, false);
    }
    Stream& s = Begin();
    NATIVE_DIAGNOSTIC(++stats.copies);
    if (r.FrameDumpActive()) {
        r.FrameDumpEvent(fmt::format("copy {:#x}{} <- {:#x}{} ({:#x} bytes)", dst,
                                     dst_gds ? " (GDS)" : "", src, src_gds ? " (GDS)" : "",
                                     num_bytes)); // NAT-117
    }
    // PERF-GT7-044: what it reads as well as what it overwrites.
    if (!src_gds) {
        WritebacksBefore(src, num_bytes);
    }
    if (!dst_gds) {
        WritebacksBefore(dst, num_bytes);
    }
    SendWritebacksDue(); // FIX-GT7-040
    const vk::Buffer gds_buffer{Handle<VkBuffer_T>(gds->NativeHandle())};
    auto source = src_gds ? std::optional{std::pair{gds_buffer, u64(src)}}
                                : GuestBuffer(src, num_bytes, false);
    const u64 before_destination = TakenInNow(); // FEAT-SGT-079 (S14)
    const auto dest = dst_gds ? std::optional{std::pair{gds_buffer, u64(dst)}}
                              : GuestBuffer(dst, num_bytes, true);
    // FIX-SGT-042: written in place (a listed range) while a region covers it.
    const bool in_place = !dst_gds && dest && Ctx().last_bound == Bound::InPlace &&
                          !InPlaceDmaWritebackKept() && RegionOver(dst, num_bytes) != nullptr;
    if (!src_gds && TakenInNow() != before_destination) source = GuestBuffer(src, num_bytes, false);
    WritebackPlan candidate;
    const std::pair<VAddr, u64> written{dst, num_bytes};
    if (!dst_gds && !in_place && !PrepareRegionWriteback(candidate, std::span{&written, 1}, false)) {
        ASSERT_MSG(false, "native region writeback preflight failed before copy");
        return;
    }
    std::shared_ptr<WritebackPlan> writeback;
    if (!candidate.parts.empty() || !candidate.forget_pages.empty() || candidate.skipped_listed)
        writeback = std::make_shared<WritebackPlan>(std::move(candidate));
    if (source && dest) {
        GlobalBarrier();
        if (writeback) {
            try { Native::ReserveAdditional(s.writeback_plan_leases, 2); }
            catch (...) { UNREACHABLE_MSG("native copy writeback retention allocation failed"); }
        }
        if (writeback) ApplyRegionWritebackFallback(*writeback);
        RetainRegionPlan(writeback);
        CmdBuf{s.cmd}.copyBuffer(source->first, dest->first,
                                 vk::BufferCopy{.srcOffset = source->second,
                                                .dstOffset = dest->second,
                                                .size = num_bytes});
        if (in_place) { // FIX-SGT-042: the regions over it get the bytes too, from the same source
            NoteInPlaceDma(dst, num_bytes, src_gds ? "GDS copy" : "copy");
            for (auto it = RegionsFrom(dst, dst + num_bytes); it.More(); it.Next()) { // FEAT-SGT-079 (S13)
                const VAddr begin = std::max<VAddr>(dst, it->begin);
                const VAddr end = std::min<VAddr>(dst + num_bytes, it->end);
                if (begin < end) {
                    CmdBuf{s.cmd}.copyBuffer(
                        source->first,
                        vk::Buffer{Handle<VkBuffer_T>(it->buffer->NativeHandle())},
                        vk::BufferCopy{.srcOffset = source->second + (begin - dst),
                                       .dstOffset = begin - it->begin,
                                       .size = end - begin});
                }
            }
        }
        s.buffers_written = true;
        ++s.commands;
    } else if (!dst_gds && !src_gds) {
        if ((!source && RegionOver(src, num_bytes)) || (!dest && RegionOver(dst, num_bytes))) return;
        if (r.memory->IsValidMapping(dst, num_bytes) &&
            Native::Readable(reinterpret_cast<const void*>(src), num_bytes)) {
            std::memcpy(reinterpret_cast<void*>(dst), reinterpret_cast<const void*>(src),
                        num_bytes);
        }
    } else {
        static std::atomic<u32> logged{};
        if (Sample(logged)) {
            LOG_WARNING(Render_Vulkan, "NAT-101: GDS copy {:#x} <- {:#x} ({} bytes) dropped", dst,
                        src, num_bytes);
        }
    }
    if (!dst_gds) {
        RecordRegionWriteback(writeback);
        GpuWrote(dst, num_bytes, nullptr, true); // NAT-119
    }
}

void NativeRenderer::NoteInPlaceDma(VAddr address, u64 size, const char* what) {
    static std::atomic<u32> logged{};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 8) {
        LOG_WARNING(Render_Vulkan, "FIX-SGT-042: {} {:#x}+{:#x} written in place under a region: "
                    "no write-back from the region, the region gets the bytes", what, address, size);
    }
}

bool NativeRenderer::InlineWrite(VAddr address, std::span<const u8> data) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::FillCopyWrite}; // DIAG-SGT-023
    Native::LockTime::NoteJobKind(Native::LockTime::JobFill); // FEAT-SGT-079 (ordered1)
    // FEAT-SGT-079: from a label's job (WRITE_DATA): the maps' books go in order, and refused here the caller
    // may write it at once.
    AmdGpu::DrawPipe::TakeTurn();
    if (data.empty() || data.size() % 4 != 0 || data.size() > 65536 || address % 4 != 0) {
        return false;
    }
    NoteHistory(address, data.size(), 6, 0); // DIAG-187 (diagnosis)
    YieldToMappingChanges(); // PERF-GTS-368
    Native::LockTime::Lock lock{mutex, Native::LockTime::SiteFill}; // FEAT-SGT-079 (LOCKTIME)
    SnapshotLease::MarkUnsafe(address, data.size(), 16);
    auto* direct = r.buffer_cache.GetDirectMemory();
    if (!direct || !direct->EnsureImported(address, data.size())) {
        return false;
    }
    const auto found = direct->FindBuffer(address, data.size());
    if (!found) {
        return false;
    }
    Stream& s = Begin();
    WritebacksBefore(address, data.size()); // PERF-GT7-044
    GlobalBarrier();
    CmdBuf{s.cmd}.updateBuffer(found->first->Handle(), found->second, data.size(), data.data());
    registry->ForgetFills(address, data.size()); // FIX-GT7-036: the bytes are no longer the fill
    // NAT-146: a region over the range holds what the GPU reads there: it gets the bytes too.
    for (auto it = RegionsFrom(address, address + data.size()); // PERF-SGT-031, FEAT-SGT-079 (S13)
         it.More(); it.Next()) {
        Region& region = *it;
        const VAddr begin = std::max<VAddr>(address, region.begin);
        const VAddr end = std::min<VAddr>(address + data.size(), region.end);
        if (begin < end) {
            CmdBuf{s.cmd}.updateBuffer(vk::Buffer{Handle<VkBuffer_T>(region.buffer->NativeHandle())},
                                       begin - region.begin, end - begin,
                                       data.data() + (begin - address));
        }
    }
    // NAT-150: and mirrors.
    for (auto it = FirstMirror(address);
         it != mirrors.end() && it->second.begin < address + data.size(); ++it) {
        const Mirror& mirror = it->second;
        const VAddr begin = std::max<VAddr>(address, mirror.begin);
        const VAddr end = std::min<VAddr>(address + data.size(), mirror.end);
        CmdBuf{s.cmd}.updateBuffer(vk::Buffer{Handle<VkBuffer_T>(mirror.buffer->NativeHandle())},
                                   begin - mirror.begin, end - begin,
                                   data.data() + (begin - address));
        for (u64 g = (begin - mirror.begin) / MirrorGranule;
             g <= (end - 1 - mirror.begin) / MirrorGranule && g < mirror.hashes.size(); ++g) {
            const_cast<Mirror&>(mirror).hashes[g] = 0; // FIX-176
        }
    }
    s.buffers_written = true;
    ++s.commands;
    NATIVE_DIAGNOSTIC(++stats.inline_writes);
    return true;
}

void NativeRenderer::CancelLinearDownloads(VAddr address, u64 size) {
    // Removing the queue entry permits a surviving target to be admitted again.
    Native::CancelOverlappingLinearPlans(pending_linear_downloads, writebacks, [&](const auto* entry) {
        const bool overlaps = Native::LinearDownloadOverlaps(entry->info.guest_address,
                                                             entry->info.guest_size, address, size);
        if (overlaps) EraseQueuedWriteback(entry); // FEAT-SGT-079: every context's queue
        return overlaps;
    });
}

void NativeRenderer::OnUnmap(VAddr address, u64 size) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::Mapping}; // DIAG-SGT-023
    // PERF-GTS-368: which part of an unmap waits (the guest-unmap trace has it as one phase).
    Native::SlowCallTrace<5> trace{true, "native-unmap",
        {"ui", "unwatch", "registry", "renderer-lock", "drop"}};
    trace.Next(0, address, size);
    if (UiHires::Enabled()) {
        auto& ui = UiHires::Get();
        std::scoped_lock lock{ui.mutex};
        for (auto it = ui.proxies.begin(); it != ui.proxies.end();) {
            const auto base = it->first;
            const u64 bytes = u64(it->second.native.width) * it->second.native.height * 4;
            if (size != 0 && ((base >= address && base - address < size) ||
                              (address >= base && address - base < bytes))) {
                UiHires::MarkStale(it->second, false);
                UiHires::Retire(ui, it->second);
                for (auto& known : ui.addresses) {
                    VAddr expected = base;
                    known.compare_exchange_strong(expected, 0);
                }
                it = ui.proxies.erase(it);
            } else {
                ++it;
            }
        }
    }
#if !defined(NDEBUG)
    if (Native::WatchedTexture(address, address + size)) {
        LOG_WARNING(Render_Vulkan, "FIX-153 watch: unmap {:#x}+{:#x}", address, size);
    }
#endif
    Native::ForgetReadable(address, size); // NAT-147
    // FIX-153: the pages stop being watched (Ryty tells before it unmaps them). Memory mapped
    // there again comes writable; a watch left in place counted as one in the page manager but
    // protected nothing, and was never set again (the page was "watched"). GT Sport maps a car's
    // models and textures into the same memory each time: the showroom's 32x32 lighting texture
    // kept the zeros of the fresh mapping, and the car screens came out blown out.
    trace.Next(1);
    if (size != 0) {
        UnwatchPages(VideoCore::PageManager::GetPageAddr(address),
                     VideoCore::PageManager::GetNextPageAddr(address + size - 1));
    }
    trace.Next(2);
    registry->Invalidate(address, size, Native::ImageRegistry::Stale::Unmap);
    trace.Next(3);
    Native::LockTime::FreeGate free_gate; // FEAT-SGT-079 (free4): no draw runs without the lock past here
    mapping_waiters.fetch_add(1, std::memory_order_acq_rel); // PERF-GTS-368
    Native::LockTime::Lock lock{mutex, Native::LockTime::SiteMapping}; // FEAT-SGT-079 (LOCKTIME)
    mapping_waiters.fetch_sub(1, std::memory_order_acq_rel);
    VersionSourceScope version_source{*this, VersionSource::Mapping}; // FEAT-SGT-079
    trace.Next(4);
    CancelLinearDownloads(address, size);
    if (FaultAheadEnabled() && size != 0) {
        page_watches.ClearExclusions(VideoCore::PageManager::GetPageAddr(address),
                                    VideoCore::PageManager::GetNextPageAddr(address + size - 1));
    }
    DropRegionsOver(address, size, MirrorUnmapDrop);
    ++buffer_hard_generation;   // PERF-GT7-047: invalidates even disjoint memos // FEAT-SGT-079 (free45): the hard generation first
    std::atomic_thread_fence(std::memory_order_release);
    ++buffer_generation;        // OPT-003
    Native::MemoCountNow(Native::MemoMoveHard); // FEAT-SGT-084
    ++unmap_generation;         // OPT-002
}

u32 NativeRenderer::DropRegionsOver(VAddr address, u64 size, u32 mirror_reason) {
    // NAT-146, FIX-GT7-086: regions over the range go (the device frees their buffers once the
    // GPU is done with them), and the mirrors over it. With `mutex` held. Returns how many.
    TurnStop turn_stop{*this, 3}; // FEAT-SGT-079: before any lock
    S10EmitScope s10_emit{*this}; // FEAT-SGT-079 (S10): its intent, once the locks are released
    if (region_execute) S15Start(s15_scan_drops ? S15ScanDrop : S15Drop, nullptr); // FEAT-SGT-079 (S15)
    u32 dropped = 0;
    std::vector<std::pair<VAddr, VAddr>> map_dropped; // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1)
    const bool retire = S12(); // FEAT-SGT-079 (S12): dropped regions stay whole until freed
    std::vector<RegionNode> kept;
    // FEAT-SGT-079 (S14): on a recorder in a job (sampled), the regions to drop found in the view
    // as well and compared with those the live map drops (in turn: the same).
    S14Extents s14_view;
    const auto s14_from = region_writers ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const bool s14_plan = region_writers && S14ViewExtents(s14_view, S14Drop);
    std::vector<VAddr> s14_drops, live_drops;
    if (s14_plan) {
        for (const auto& [base, extent] : s14_view) {
            if (extent.begin < address + size && extent.end > address) s14_drops.push_back(extent.begin);
        }
    }
    const u64 s14_ns = s14_plan ? S14Since(s14_from) : 0;
    {
        std::unique_lock map_lock{buffer_map_mutex}; // OPT-010
        for (auto it = regions.begin(); it != regions.end();) {
            if (it->second.begin < address + size && it->second.end > address) {
                StampBuffers(it->second.begin, it->second.end); // FEAT-SGT-084
                Native::MemoCountNow(Native::MemoMoveRegionDrop);
                if (s14_plan) live_drops.push_back(it->second.begin); // FEAT-SGT-079 (S14)
                buffer_log.Note(it->second.begin, it->second.end);
                retired_watch_ranges.emplace_back(it->second.begin, it->second.end);
                ChunkGateChange(it->second.begin, it->second.end); // FEAT-SGT-079
                if (map_count) map_dropped.emplace_back(it->second.begin, it->second.end);
                NoteHistory(it->second.begin, it->second.end - it->second.begin, 11,
                            0); // DIAG-187 (diagnosis)
                NoteOwnedMapChange(); // PERF-GT7-133
                Native::LockTime::NoteOrdered(Native::LockTime::OrdRegion); // FEAT-SGT-079 (ordered1)
                if (retire) {
                    S12Hold(&it->second); // FEAT-SGT-079 (free12): before the rebuild publishes it
                    kept.push_back(regions.extract(it++)); // FEAT-SGT-079 (S12)
                } else {
                    if (it->second.buffer) { // FEAT-SGT-079 (free14): the handle check's unlink
                        Native::DeadHandles::Retiring(it->second.buffer->NativeHandle(),
                                                      Native::DeadHandles::DeadBuffer,
                                                      "a region dropped (DropRegionsOver, S12 not in force)",
                                                      it->second.begin, it->second.end);
                    }
                    it = regions.erase(it);
                }
                ++dropped;
            } else {
                ++it;
            }
        }
        if (s14_plan) S14Planned(S14Drop, s14_drops == live_drops, address, address + size, s14_ns);
        if (dropped != 0) RebuildRegionIndex(); // PERF-SGT-046
        if (!kept.empty()) S12Retire(std::move(kept), 1); // FEAT-SGT-079 (S12)
    }
    for (const auto& [from, to] : map_dropped) { // FEAT-SGT-079: its page books go with it
        NoteMapChange(MapRegionDropped, from, to);
        MapRangeCleared(MapRegionDirty, from, to);
        MapRangeCleared(MapCpuPages, from, to);
        MapRangeCleared(MapGpuPages, from, to);
    }
    const size_t mirrors_before = mirrors.size();
    DropMirrors(address, size, mirror_reason); // NAT-150
    dropped += u32(mirrors_before - mirrors.size());
    {
        std::scoped_lock pending_lock{region_dirty_mutex}; // FIX-173
        // PERF-SGT-334: these tables are keyed by page (or 64 KB chunk) addresses, so the keys
        // over the range are looked up instead of walking each table for every range dropped.
        // A page's copy goes when the page starts in the range, the rest when they overlap it.
        const VAddr end = address + size;
        const VAddr first_page = Common::AlignDown(address, 4096);
        Native::EraseKeysIn(page_snapshots, Common::AlignUp(address, 4096), end, 4096);
        Native::EraseKeysIn(cpu_recent_pages, first_page, end, 4096);
        Native::EraseKeysIn(ahead_pages, first_page, end, 4096);
        Native::EraseKeysIn(remapped_pages, first_page, end, 4096);
        Native::EraseKeysIn(fault_chunks, Common::AlignDown(address, 64_KB), end, 64_KB);
        Native::EraseKeysIn(downloaded_ranges, first_page, end, 4096);
        if (!flush_current_pages.empty()) { // PERF-GT7-262: held marks go with the downloads
            flush_current_pages.erase(flush_current_pages.lower_bound(first_page),
                                      flush_current_pages.lower_bound(end));
        }
    }
    if (map_count) MapRangeCleared(MapDownloads, Common::AlignDown(address, 4096), address + size); // FEAT-SGT-079
    return dropped;
}

void NativeRenderer::OnNewMapping(VAddr address, u64 size) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::Mapping}; // DIAG-SGT-023
    if (!size) return;
    Native::LockTime::FreeGate free_gate; // FEAT-SGT-079 (free4): no draw runs without the lock past here
    mapping_waiters.fetch_add(1, std::memory_order_acq_rel); // PERF-GTS-368
    Native::LockTime::Lock lock{mutex, Native::LockTime::SiteMapping}; // FEAT-SGT-079 (LOCKTIME)
    mapping_waiters.fetch_sub(1, std::memory_order_acq_rel);
    VersionSourceScope version_source{*this, VersionSource::Mapping}; // FEAT-SGT-079
    CancelLinearDownloads(address, size);
    std::optional<std::vector<Native::MappingRefreshRange>> plan;
    std::unordered_set<VAddr> prepared_pages;
    try {
        plan = Native::PlanMappingRefresh(regions, address, size);
        if (!plan) {
            UNREACHABLE_MSG("new guest mapping is not safely page aligned");
            std::terminate();
        }
        {
            std::scoped_lock books{write_books_mutex}; // FEAT-SGT-079: the reserve may move the list
            for (const auto& range : *plan) {
                auto& region = regions.at(range.region);
                const auto count = (range.end - range.first) / 4096;
                Native::ReserveAdditional(region.dirty_pages, count);
                for (VAddr page = range.first; page < range.end; page += 4096)
                    prepared_pages.insert(page);
            }
        }
        {
            std::scoped_lock dirty_lock{region_dirty_mutex};
            remapped_pages.reserve(remapped_pages.size() + prepared_pages.size());
        }
        Native::ReserveAdditional(retired_watch_ranges, mirrors.size());
    } catch (...) {
        UNREACHABLE_MSG("new guest mapping refresh preflight failed");
        std::terminate();
    }
    // Notification follows a successful guest mapping. Old aliases imported in the
    // unmap/map gap stay leased until the GPU completes their actual submission.
    if (auto* direct = r.buffer_cache.GetDirectMemory()) direct->OnUnmap(address, size);
    std::vector<VAddr> map_remapped; // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1)
    {
        std::scoped_lock books{write_books_mutex}; // FEAT-SGT-079: before region_dirty_mutex
        std::scoped_lock dirty_lock{region_dirty_mutex};
        for (const auto& range : *plan) {
            auto& region = regions.at(range.region);
            diag_region_marks[2].fetch_add((range.end - range.first) / 4096,
                                           std::memory_order_relaxed); // DIAG-GTS-411
            for (VAddr page = range.first; page < range.end; page += 4096) {
                if (map_count) map_remapped.push_back(page);
                region.dirty_pages.push_back(page);
                region.cpu_pages->erase(page);
                region.gpu_pages->erase(page);
                page_snapshots.erase(page);
                cpu_recent_pages.erase(page);
                ahead_pages.erase(page);
                downloaded_ranges.erase(page);
                if (!flush_current_pages.empty()) flush_current_pages.erase(page); // PERF-GT7-262
            }
            region.dirty_sorted = false;
            region.dirty_any.Set(!region.dirty_pages.empty()); // FEAT-SGT-079
        }
        remapped_pages.merge(prepared_pages);
    }
    if (map_count && !map_remapped.empty()) { // FEAT-SGT-079: dirty again, their G marks gone
        MapPagesCleared(MapCpuPages, std::vector<VAddr>(map_remapped));
        MapPagesCleared(MapGpuPages, std::vector<VAddr>(map_remapped));
        MapPagesCleared(MapDownloads, std::vector<VAddr>(map_remapped));
        MapPagesSet(MapRegionDirty, std::move(map_remapped));
    }
    DropMirrors(address, size, MirrorUnmapDrop);
    ++buffer_hard_generation; // FEAT-SGT-079 (free45): the hard generation first
    std::atomic_thread_fence(std::memory_order_release);
    ++buffer_generation;
    Native::MemoCountNow(Native::MemoMoveHard); // FEAT-SGT-084
    ++unmap_generation;
    registry->InvalidateNewMapping(address, size);
}

void NativeRenderer::WatchPages(VAddr address, u64 size) {
    const VAddr begin = VideoCore::PageManager::GetPageAddr(address);
    const VAddr end = VideoCore::PageManager::GetNextPageAddr(address + size - 1);
    [[maybe_unused]] const auto fresh = page_watches.Track(begin,end,[&](VAddr run,u64 bytes) {
        r.page_manager.UpdatePageWatchers(run,bytes,VideoCore::PageOp::Track);
    });
#if !defined(NDEBUG)
    if (Native::WatchedTexture(begin,end)) {
        LOG_WARNING(Render_Vulkan, "FIX-153 watch: watch {:#x}-{:#x}, {} pages newly watched",
                    begin,end,fresh);
    }
#endif
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-356: diagnostics builds only
    // DIAG-SGT-013: who write-protects pages in a listed in-place range (GT7's GPU culling block
    // faulted on its compute queue pointer with FIX-SGT-012 in place). The first 24, with the
    // caller's offset in libSceVideoOut.prx for symbolizing.
    static std::atomic<u32> listed_logged{0};
    if (fresh != 0 && listed_logged.load(std::memory_order_relaxed) < 24 &&
        std::ranges::any_of(NativeInplaceRanges(), [&](const auto& range) {
            return begin < range.second && end > range.first;
        }) && listed_logged.fetch_add(1, std::memory_order_relaxed) < 24) {
        HMODULE self{};
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&listed_logged), &self);
        const auto caller = reinterpret_cast<uintptr_t>(_ReturnAddress()) -
                            reinterpret_cast<uintptr_t>(self);
        LOG_WARNING(Render_Vulkan,
                    "DIAG-SGT-013: pages {:#x}-{:#x} in a listed in-place range watched ({} newly), "
                    "caller libSceVideoOut.prx+{:#x}, frame {}",
                    begin, end, fresh, caller, frame);
    }
#endif
}

void NativeRenderer::UnwatchPages(VAddr begin, VAddr end) {
    SnapshotLease::ProtectionTransition protection_transition{begin, end > begin ? end - begin : 0};
    page_watches.Untrack(begin,end,[&](VAddr run,u64 bytes) {
        r.page_manager.UpdatePageWatchers(run,bytes,VideoCore::PageOp::Untrack);
    });
}

void NativeRenderer::ReleaseUnusedWatches() {
    std::scoped_lock watch_lock{fill_watch_mutex};
    Native::SlowCallTrace<2> trace{true, "retired-page-watches", {"live-ranges", "unwatch"}};
    if (Ctx().snapshot_upload_memo && SnapshotLease::Requested()) {
        // Reserve before removing ownership: an allocation failure must leave
        // every existing watch represented in the lease table.
        retired_watch_ranges.reserve(retired_watch_ranges.size() +
            SnapshotLease::OwnedRanges{}.ranges.size());
        const auto released = Ctx().snapshot_upload_memo->leases.ReleaseUnsafe(false);
        for (size_t i = 0; i < released.count; ++i) {
            const auto range = released.ranges[i];
            retired_watch_ranges.emplace_back(range.address, range.address + range.size);
        }
        // Stale menu/race ranges must not permanently consume the bounded
        // table. This removes source metadata only; upload bindings retain
        // their own lifetime, and all live owners below still retain watches.
        const auto idle = Ctx().snapshot_upload_memo->leases.ReleaseUnused(
            frame + (frame != UINT64_MAX), 120);
        LEASE_COUNT(Ctx().snapshot_upload_memo->lease_idle_retired += idle.count);
        for (size_t i = 0; i < idle.count; ++i) {
            const auto range = idle.ranges[i];
            retired_watch_ranges.emplace_back(range.address, range.address + range.size);
        }
    }
    if (retired_watch_ranges.empty()) {
        return;
    }
    // WatchPages coalesces every native owner into one page-manager watch. Removing one
    // resource may open only pages that no other image, region or mirror still needs.
    // In particular, retired mesh/texture memory can become a fiber stack: leaving its
    // unused pages read-only can prevent Windows from dispatching a subsequent write fault.
    std::vector<std::pair<VAddr, VAddr>> pending;
    pending.swap(retired_watch_ranges);
    std::ranges::sort(pending);
    std::vector<std::pair<VAddr, VAddr>> ranges;
    for (const auto& range : pending) {
        if (!ranges.empty() && range.first <= ranges.back().second) {
            ranges.back().second = std::max(ranges.back().second, range.second);
        } else {
            ranges.push_back(range);
        }
    }
    for (const auto& [begin, end] : ranges) {
        std::vector<std::pair<VAddr, VAddr>> live;
        const auto retain = [&](VAddr base, VAddr limit) {
            if (base < end && limit > begin) {
                live.emplace_back(std::max(begin, VideoCore::PageManager::GetPageAddr(base)),
                                  std::min(end, VideoCore::PageManager::GetNextPageAddr(limit - 1)));
            }
        };
        registry->ForEachOverlapping(begin, end, [&](Native::ImageEntry& entry) {
            retain(entry.info.guest_address,
                   entry.info.guest_address + std::max<u64>(entry.info.guest_size, 1));
        });
        for (const auto& [base, limit] : registry->RecentFillRanges()) {
            retain(base, limit);
        }
        for (const auto& [base, region] : regions) {
            retain(region.begin, region.end);
        }
        for (const auto& [base, mirror] : mirrors) {
            retain(mirror.begin, mirror.end);
        }
        if (Ctx().snapshot_upload_memo) {
            const auto owned = Ctx().snapshot_upload_memo->leases.AllOwnedRanges();
            for (size_t i = 0; i < owned.count; ++i) {
                const auto range = owned.ranges[i];
                retain(range.address, range.address + range.size);
            }
        }
        std::ranges::sort(live);
        trace.Next(1, begin, end - begin);
        VAddr cursor = begin;
        for (const auto& [base, limit] : live) {
            if (base > cursor) {
                UnwatchPages(cursor, base);
            }
            cursor = std::max(cursor, limit);
        }
        if (cursor < end) {
            UnwatchPages(cursor, end);
        }
        trace.Next(0);
    }
}

void NativeRenderer::OnCpuStack(VAddr address, u64 size) {
    SnapshotLease::MarkUnsafe(address, size, 4);
    // Queue forced mirror retirement before changing protection. If subsequent
    // invalidation throws, the failed registration still leaves conservative work.
    {
        std::scoped_lock lock{region_dirty_mutex};
        pending_stack_retirements.emplace_back(Common::AlignDown(address, u64{4096}),
                                               Common::AlignUp(address + size, u64{4096}));
    }
    has_pending_region_writes.store(true, std::memory_order_release);
    OnCpuWrite(address, size, 0);
}
void NativeRenderer::FaultAhead(VAddr begin, VAddr end) {
    if (!FaultAheadEnabled() || !NativeRegionWritebackEnabled() || !writeback_pipeline) return;
    const VAddr chunk = begin & ~VAddr{0xffff};
    if (end > chunk + 64_KB) return;
    const u64 now = shared_frame.load(std::memory_order_relaxed);
    {
        std::scoped_lock lock{region_dirty_mutex};
        if (fault_chunks.size() >= 65536) fault_chunks.clear();
        auto [it, first] = fault_chunks.try_emplace(chunk, now);
        const bool recent = !first && now >= it->second && now - it->second <= 8;
        it->second = now;
        if (!recent) return;
    }
    std::shared_lock map_lock{buffer_map_mutex};
    const Region* region = RegionOver(begin, 4096);
    if (!region) return;
    const VAddr from = std::max(chunk, region->begin), to = std::min(chunk + 64_KB, region->end);
    for (VAddr page = from; page + 4096 <= to; page += 4096) {
        if (page >= begin && page < end) continue;
        page_watches.CaptureAndUntrack(page, [&] {
                std::scoped_lock lock{region_dirty_mutex};
                const auto it = cpu_recent_pages.find(page);
                if (it == cpu_recent_pages.end() || now < it->second || now - it->second > 600)
                    return false;
                if (!page_snapshots.contains(page)) {
                    auto copy = std::make_unique<std::array<u8, 4096>>();
                    if (!Native::CopyPageWithoutFault(copy->data(), reinterpret_cast<void*>(page), 4096))
                        return false;
                    page_snapshots.emplace(page, std::move(copy));
                    ++snapshots_taken; // PERF-SGT-473
                }
                ahead_pages.insert(page);
                return true;
            }, [&](VAddr address, u64 bytes) {
                SnapshotLease::ProtectionTransition protection_transition{address, bytes};
                r.page_manager.UpdatePageWatchers(address, bytes, VideoCore::PageOp::Untrack);
                std::scoped_lock lock{region_dirty_mutex};
                pending_region_writes.emplace_back(address, address + bytes);
                diag_region_marks[1].fetch_add(bytes / 4096, std::memory_order_relaxed); // DIAG-GTS-411
                has_pending_region_writes.store(true, std::memory_order_release);
        });
    }
}

void NativeRenderer::OnCpuWrite(VAddr address, u64 size, u64 exact) {
    SnapshotLease::MarkUnsafe(address, std::max<u64>(size, 1), 2);
    // DIAG-194 (diagnosis, SHADGT_DIAG_FAULT_COST=1)
    static const bool timed = [] {
        const char* env = Common::DiagEnv("SHADGT_DIAG_FAULT_COST");
        return env && env[0] == '1';
    }();
    auto lap = timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const auto split = [&](u32 part) {
        if (!timed) {
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        g_fault_part_ns[part].fetch_add(
            std::chrono::duration_cast<std::chrono::nanoseconds>(now - lap).count(),
            std::memory_order_relaxed);
        lap = now;
    };
    if (timed) {
        g_fault_count.fetch_add(1, std::memory_order_relaxed);
    }
    // The written pages stop being watched (so they open up and the write goes on), and the
    // textures over them are uploaded again when next used (which watches them again).
    const VAddr begin = VideoCore::PageManager::GetPageAddr(address);
    const VAddr end = VideoCore::PageManager::GetNextPageAddr(address + std::max<u64>(size, 1) - 1);
#if !defined(NDEBUG)
    if (Native::WatchedTexture(begin, end)) {
        LOG_WARNING(Render_Vulkan, "FIX-153 watch: CPU write fault {:#x}+{:#x} (exact {:#x}); "
                    "memory {}", address, size, exact, Native::WatchedBytes(address));
    }
#endif
    NoteHistory(begin, end - begin, 7, exact != 0 ? address + exact : 0); // DIAG-187 (diagnosis)
    if (RyDiag::Enabled()) {
        NoteFaultPages(begin, end); // DIAG-GT7-010
    }
    // FIX-173: a region page holds what the GPU wrote there, which guest memory never got; a
    // CPU write to the page copies in only the bytes the CPU changed (RefreshRegion compares
    // with this copy of the page from before the write), not the whole page from guest memory.
    // Copying whole pages put stale guest bytes over the GPU's results: GT Sport computes the
    // cockpit's light from its interior capture into 64 bytes at 0x1000e317c0 every third
    // frame, and the CPU writes other data in that page every frame, so the cockpit was lit in
    // one frame of three and dark in the other two.
    // PERF-107: each page's copy is taken before any lock is held (the page can't change: it is
    // still protected, and other threads writing it fault and wait in here too), and kept under
    // the lock before the page opens: once it is open, another thread's copy of it may hold a
    // write already, and the copy kept must predate them all. (Kept after the page opened, a
    // fault racing on the same page lost the other thread's write: stale data in regions, and
    // the GPU faulted - device lost - in most races.) Taken under the region lock, each fault
    // waited ~2.5 us for the recorder.
    split(0);
    bool region_fault = false; // PERF-GT7-030
    if (end - begin <= 64_KB) {
        bool in_region = false;
        {
            std::shared_lock map_lock{buffer_map_mutex};
            in_region = RegionOver(begin, end - begin) != nullptr;
        }
        region_fault = in_region;
        if (in_region) {
            boost::container::small_vector<
                std::pair<VAddr, std::unique_ptr<std::array<u8, 4096>>>, 2>
                copies;
            for (VAddr page = begin; page < end; page += 4096) {
                auto copy = std::make_unique<std::array<u8, 4096>>();
                if (Core::RytyMemory::GuardedCopy(copy->data(),
                                                  reinterpret_cast<const void*>(page), 4096)) {
                    copies.emplace_back(page, std::move(copy));
                }
            }
            std::scoped_lock pending_lock{region_dirty_mutex};
            for (auto& [page, copy] : copies) {
                auto& slot = page_snapshots[page];
                if (!slot) {
                    slot = std::move(copy); // the first write since the page was copied in counts
                    ++snapshots_taken; // PERF-SGT-473
                }
            }
        }
    }
    if (WritebackRaceDiag()) {
        // DIAG-176: a CPU write into guest memory a FIX-194 write-back will still copy over (the
        // GPU hasn't run it yet): what the CPU writes there now may be lost.
        const u64 known = r.scheduler.GetWorkSemaphore()->KnownGpuTick();
        std::scoped_lock race_lock{writeback_race_mutex};
        while (!pending_writebacks.empty() && pending_writebacks.front().tick <= known) {
            pending_writebacks.pop_front();
        }
        ++writeback_race_faults;
        for (const auto& pending : pending_writebacks) {
            if (pending.begin < end && pending.end > begin && pending.tick > known) {
                const u64 hits = ++writeback_race_hits;
                if (hits <= 40 || hits % 1000 == 0) {
                    LOG_WARNING(Render_Vulkan,
                                "DIAG-176: CPU write {:#x}+{:#x} (frame {}) into a write-back "
                                "{:#x}..{:#x} of frame {} the GPU hasn't run (tick {}, GPU at {}); "
                                "{} such writes so far",
                                address, size, frame, pending.begin, pending.end, pending.frame,
                                pending.tick, known, hits);
                }
                break;
            }
        }
    }
    {
        std::scoped_lock watch_lock{fill_watch_mutex};
        UnwatchPages(begin, end);
        Native::UploadCause::ScopedCpuFault cause{address,size,exact};
        registry->CpuWrite(begin, end - begin, exact != 0 ? (address - begin) + exact : 0);
    }
    NATIVE_DIAGNOSTIC(++stats.cpu_writes);
    // NAT-114: pages of regions written by the CPU (a fault on any thread) are copied in before
    // the region's next use; the recorder sorts them to their regions.
    {
        std::scoped_lock pending_lock{region_dirty_mutex};
        pending_region_writes.emplace_back(begin, end);
        diag_region_marks[0].fetch_add((end - begin) / 4096, std::memory_order_relaxed); // DIAG-GTS-411
    }
    has_pending_region_writes.store(true, std::memory_order_release);
    FaultAhead(begin, end);
}

void NativeRenderer::NoteFaultPages(VAddr begin, VAddr end) {
    const u64 now = shared_frame.load(std::memory_order_relaxed);
    std::scoped_lock lock{fault_pages_mutex};
    for (VAddr page = begin; page < end; page += 4096) {
        if (fault_pages.size() >= 65536 && !fault_pages.contains(page)) {
            return;
        }
        FaultPage& p = fault_pages[page];
        const u64 gap = now - p.last_frame;
        if (p.faults == 0 || gap >= 32) {
            p.frames = 1;
        } else if (gap != 0) {
            p.frames = (p.frames << gap) | 1u;
        }
        p.last_frame = now;
        ++p.faults;
    }
}

std::string NativeRenderer::FaultPagesText() {
    std::unordered_map<VAddr, FaultPage> pages;
    {
        std::scoped_lock lock{fault_pages_mutex};
        pages.swap(fault_pages);
    }
    if (pages.empty()) {
        return {};
    }
    const u64 now = shared_frame.load(std::memory_order_relaxed);
    u64 faults = 0;
    u32 hot = 0;
    std::array<u32, 4> by_class{}; // region, texture up to 4 MB (hashed), larger texture, neither
    std::map<VAddr, std::pair<u32, std::string>> chunks; // 64 KB: hot pages, what one holds
    for (const auto& [page, p] : pages) {
        faults += p.faults;
        // Hot: written in 6 or more of the 8 frames up to its last write, and lately.
        if (now - p.last_frame > 8 || std::popcount(p.frames & 0xffu) < 6) {
            continue;
        }
        ++hot;
        bool region = false;
        {
            std::shared_lock map_lock{buffer_map_mutex};
            region = RegionOver(page, 4096) != nullptr;
        }
        u64 biggest = 0;
        std::string what;
        registry->ForEachOverlapping(page, page + 4096, [&](Native::ImageEntry& entry) {
            if (entry.from_cpu && entry.info.guest_size > biggest) {
                biggest = entry.info.guest_size;
                what = fmt::format("texture {:#x} {}x{} {} ({} KB)", entry.info.guest_address,
                                   entry.info.size.width, entry.info.size.height,
                                   vk::to_string(entry.info.pixel_format),
                                   entry.info.guest_size >> 10);
            }
        });
        const size_t cls = region ? 0 : biggest == 0 ? 3 : biggest <= 4_MB ? 1 : 2;
        ++by_class[cls];
        auto& chunk = chunks[page & ~VAddr{0xFFFF}];
        ++chunk.first;
        if (chunk.second.empty()) {
            chunk.second = region ? std::string{"region"} : biggest ? what : std::string{"neither"};
        }
    }
    std::vector<std::pair<u32, VAddr>> busiest;
    for (const auto& [chunk, info] : chunks) {
        busiest.emplace_back(info.first, chunk);
    }
    std::ranges::sort(busiest, std::greater{});
    std::string top;
    for (size_t i = 0; i < std::min<size_t>(busiest.size(), 6); ++i) {
        top += fmt::format("; {:#x} {} hot pages: {}", busiest[i].second, busiest[i].first,
                           chunks[busiest[i].second].second);
    }
    return fmt::format("{} CPU write faults on {} pages; {} pages written in 6+ of 8 frames: {} in "
                       "regions, {} in textures up to 4 MB, {} in larger textures, {} neither{}",
                       faults, pages.size(), hot, by_class[0], by_class[1], by_class[2],
                       by_class[3], top);
}

u32 NativeRenderer::ReadGds(u32 gds_offset) {
    u32 value = 0;
    if (gds_offset + sizeof(u32) <= gds->Size()) {
        std::memcpy(&value, gds->Mapped() + gds_offset, sizeof(value));
    }
    return value;
}

} // namespace Vulkan
