// REFACTOR-SGT-308: NativeRenderer's image writebacks, upload chunks and descriptor pools, moved from vk_rasterizer_native.cpp.
#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"
#include <map>
#include <unordered_set>

namespace Vulkan {

namespace {

constexpr u32 SpliceAfter = 512; ///< commands per list before it is run and submitted
} // namespace


// FIX-SGT-140 (diagnosis, SHADGT_DIAG_OOM_EVERY=<n>, diagnostics builds only): every nth upload
// chunk a caller can do without, and every nth write-back, fails as if device memory had run
// out, so the recovery paths run without a full card.
static bool DiagForcedOutOfMemory() {
    if constexpr (!Common::DiagnosticsBuilt) {
        return false;
    } else {
        static const u64 every = [] {
            const char* env = Common::DiagEnv("SHADGT_DIAG_OOM_EVERY");
            return env && *env ? u64{std::strtoull(env, nullptr, 10)} : u64{0};
        }();
        static std::atomic<u64> calls{};
        return every != 0 && calls.fetch_add(1, std::memory_order_relaxed) % every == every - 1;
    }
}

static bool GtsCpuWritebackNow(const Native::ImageEntry* entry) {
    return gts_cpu_writeback_now.load(std::memory_order_relaxed) &&
           entry->info.guest_address >= InplaceFrom();
}

// PERF-GT7-044: NAT-112 writes a small picture back to guest memory once a frame, when the frame
// ends, for the CPU to read (GT Sport's auto exposure), and not after every draw into it. GT7 draws
// ~100 such pictures a frame: on its pre-race screens ~210 write-backs a frame, nearly all tiled (a
// copy, a tiling dispatch and their barriers each) took 17% of the GPU's time in a GPU Trace.
// SHADGT_NATIVE_WRITEBACK_EACH=1: after each draw, as before.
bool NativeRenderer::QueueWriteback(const Native::ImageEntry* entry) {
    static const bool each = [] {
        const char* env = std::getenv("SHADGT_NATIVE_WRITEBACK_EACH");
        return env && env[0] == '1';
    }();
    // PERF-GT7-205: GT7's CPU reads back only its R16G16B16A16 float and R32 float small pictures
    // (exposure-like: 16x16, 64x32). The rest (~7k a second at Tokyo, 64 KB tiles each, most of
    // them 128x128 and 64x64 B10G11R11) were read back only by this renderer: region refreshes
    // and texture hashes, which have the GPU's copy already. Not writing them back saved
    // 121 +- 15 MB/s from the GPU over PCIe (RTX 4070, Tokyo replay, in-run A/B), picture the same.
    // Pictures in CPU-mapped memory (0xe0'0000'0000 and up: photos, thumbnails) still go back.
    static const bool gt7_cpu_formats_only = [] {
        const char* env = std::getenv("SHADGT_GT7_WRITEBACK_ALL");
        return Common::IsGt7() && !(env && env[0] == '1');
    }();
    if (gt7_cpu_formats_only && entry->info.guest_size <= 256_KB &&
        entry->info.guest_address < 0xe000000000ULL &&
        entry->info.pixel_format != vk::Format::eR16G16B16A16Sfloat &&
        entry->info.pixel_format != vk::Format::eR32Sfloat) {
        return false;
    }
    if (each || entry->info.guest_size > 64_KB || GtsCpuWritebackNow(entry)) {
        TagWriteback(entry, false); // FEAT-SGT-079
        if (!WbQueued(entry)) {
            Native::LockTime::NoteFreeRead(Native::LockTime::FreeWritebackQueued); // FEAT-SGT-079 (free3): queued
            WbQueue().push_back(const_cast<Native::ImageEntry*>(entry));
            WbHint(WbQueue()); // FEAT-SGT-079 (free27)
        } else {
            Native::LockTime::NoteFreeRead(Native::LockTime::FreeWritebackRead); // FEAT-SGT-079 (free3): already queued: the shared list read only
        }
        return true;
    }
    Native::LockTime::NoteFreeRead(Native::LockTime::FreeWritebackQueued); // FEAT-SGT-079 (free3): the frame's deferred list
    // Pictures of the same size at the same memory each write all of it: only the last one drawn
    // counts, and goes last.
    std::erase_if(frame_writebacks, [&](const Native::ImageEntry* other) {
        return other->info.guest_address == entry->info.guest_address &&
               other->info.guest_size == entry->info.guest_size;
    });
    frame_writebacks.push_back(const_cast<Native::ImageEntry*>(entry));
    Native::LockTime::NoteOrdered(Native::LockTime::OrdWriteback); // FEAT-SGT-079 (ordered1)
    TagWriteback(entry, true); // FEAT-SGT-079
    if (s5_books.load(std::memory_order_relaxed)) [[unlikely]] { // FEAT-SGT-079 (S5): into the deferred book
        S5Mark(Ctx().stream, {.kind = S5WbDeferred, .id = S5Id(entry), .a = entry->info.guest_address,
                              .b = entry->info.guest_size, .key = S5Job(), .frame = frame});
    }
    return true;
}

// PERF-GT7-044: work that writes memory a waiting picture covers comes after that picture, as the
// game ordered them; written back at the frame's end, the picture would overwrite the newer bytes.
// It goes at the next global barrier, before that work, and the bytes the work leaves stay right.
void NativeRenderer::WritebacksBefore(VAddr address, u64 size) {
    // FIX-GT7-040: a picture moved here when its frame ended counts too: unnoticed, it reached the
    // region only at the region's next use, over what this work writes.
    const auto meets = [&](const Native::ImageEntry* entry) {
        const VAddr begin = entry->info.guest_address;
        return address + std::max<u64>(size, 1) > begin && begin + entry->info.guest_size > address;
    };
    if (std::ranges::any_of(writebacks, meets) || std::ranges::any_of(Ctx().writebacks, meets)) {
        writebacks_due = true;
    }
    // FEAT-SGT-079 (SHADGT_RECORDER_B_GATE2): a waiting picture is this work's to send only if
    // a job up to this one drew it; another context's queued picture is not this list's.
    const u8 gate = gate_mode.load(std::memory_order_relaxed);
    const bool gated = gate != 0 && gate != 0xff && t_ctx;
    const u64 job = gated && !AmdGpu::DrawPipe::JobItem() ? AmdGpu::DrawPipe::JobNumber() : 0;
    bool reached = false, differs = false;
    u64 left = 0;
    if (gated) {
        const u8 me = u8(ContextIndex() + 1);
        for (const auto* entry : writebacks) {
            if (!meets(entry)) continue;
            reached = true;
            const auto it = writeback_tags.find(entry);
            differs |= it != writeback_tags.end() && !it->second.deferred && it->second.owner != 0 &&
                       it->second.owner != me;
        }
    }
    std::erase_if(frame_writebacks, [&](Native::ImageEntry* entry) {
        if (!meets(entry)) {
            return false;
        }
        if (gated) {
            reached = true;
            const auto it = writeback_tags.find(entry);
            if (it != writeback_tags.end() && job != 0 && it->second.job > job) {
                differs = true;
                if (gate == 2) { // drawn after this work: it goes back after it
                    ++left;
                    return false;
                }
            }
        }
        if (!WbQueued(entry)) {
            WbQueue().push_back(entry);
            WbHint(WbQueue()); // FEAT-SGT-079 (free27)
        }
        writebacks_due = true;
        if (s5_books.load(std::memory_order_relaxed)) [[unlikely]] { // FEAT-SGT-079 (S5): pulled forward here
            S5Mark(Ctx().stream, {.kind = S5WbPulled, .id = S5Id(entry), .key = S5Job(), .frame = frame});
        }
        return true;
    });
    if (reached) GateNoteOwn(GateSite::WritebacksBefore, differs, left);
}

void NativeRenderer::WritebacksBefore(DrawBindings& b) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::WritebacksBefore}; // DIAG-SGT-023
    if (b.failed) return;
    if (b.gpu_writes.empty()) return;
    Native::LockTime::NoteFreeRead(Native::LockTime::FreeWritebacksWork); // FEAT-SGT-079 (free1)
    bool needs_region_writeback = false;
    if (NativeRegionWritebackEnabled()) for (const auto [address, size] : b.gpu_writes) {
        if (!size) continue;
        if (address > UINT64_MAX - size) {
            ASSERT_MSG(false, "native writeback range overflow");
            b.failed = true;
            return;
        }
        const VAddr end = address + size;
        // FEAT-SGT-079 (S13): as the walk before (no lookup counted), from the view in a job.
        for (auto it = RegionsFrom(address, end, false); it.More() && !needs_region_writeback; it.Next()) {
            const Region& region = *it;
            const VAddr from = std::max(address, region.begin), to = std::min(end, region.end);
            if (from >= to) continue;
            if (map_count) MapReadPages(MapCpuPages, from, to, MapShape); // FEAT-SGT-079
            if (NativeInplaceWritebackEnabled() && std::ranges::any_of(NativeInplaceRanges(),
                    [&](const auto& range) { return from < range.second && range.first < to; })) {
                needs_region_writeback = true;
                break;
            }
            const VAddr first_page = Common::AlignDown(from, 4096);
            if ((to - first_page) / 4096 > region.cpu_pages->size()) {
                needs_region_writeback = std::ranges::any_of(*region.cpu_pages, [&](const auto& entry) {
                    return entry.first < to && entry.first + 4096 > from && frame >= entry.second &&
                           frame - entry.second <= 600;
                });
                continue;
            }
            for (VAddr page = Common::AlignDown(from, 4096); from < to && page < to; page += 4096) {
                const auto known = region.cpu_pages->find(page);
                const bool recent = known != region.cpu_pages->end() && frame >= known->second &&
                                    frame - known->second <= 600;
                if (recent) { needs_region_writeback = true; break; }
            }
        }
        if (needs_region_writeback) break;
    }
    if (needs_region_writeback) {
      b.region_writeback = std::make_shared<WritebackPlan>();
      if (!PrepareRegionWriteback(*b.region_writeback,
            std::span<const std::pair<VAddr, u64>>{b.gpu_writes.data(), b.gpu_writes.size()}, true)) {
        ASSERT_MSG(false, "native region writeback preflight failed before draw/dispatch");
        b.failed = true;
        return;
      }
    }
    for (const auto& [address, size] : b.gpu_writes) {
        WritebacksBefore(address, size);
    }
    // FIX-GT7-040: pictures going back first reach the regions the work writes first too.
    if (!SendWritebacksDue()) {
        return;
    }
    for (const auto& [address, size] : b.gpu_writes) {
        if (Region* region = RegionOver(address, size)) {
            ChurnScope churn_use{ChurnWorkWrite}; // FEAT-SGT-079 (SHADGT_RECORDER_B_CHURN=1)
            RefreshRegion(*region, address, size);
        }
    }
}

// FIX-GT7-041: a picture larger than NAT-112's drawn in the memory the CPU reads goes back in this
// submission, before the fence the CPU waits for. GT7 saves a car's thumbnail this way: it copies
// the finished 1920x1080 picture into two 1920x540 targets there, waits for the GPU and encodes
// them to PNG, so the saved thumbnail held what that memory held before: black. GT7 draws few such
// pictures: ten in a session with one customization. SHADGT_NATIVE_WRITEBACK_CPU=0: as before.
void NativeRenderer::WritebackForCpu(const Native::ImageEntry* entry) {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_NATIVE_WRITEBACK_CPU");
        return !(env && env[0] == '0');
    }();
    if (!on || entry->info.guest_address < InplaceFrom() || WbQueued(entry)) {
        return;
    }
    TagWriteback(entry, false); // FEAT-SGT-079
    WbQueue().push_back(const_cast<Native::ImageEntry*>(entry));
    WbHint(WbQueue()); // FEAT-SGT-079 (free27)
    static std::atomic<u32> logged{};
    if (const u32 n = logged++; n < 64) {
        LOG_WARNING(Render_Vulkan, "FIX-GT7-041: picture {:#x} {}x{} goes back for the CPU ({} so far)",
                    entry->info.guest_address, entry->info.size.width, entry->info.size.height,
                    n + 1);
    }
}

// FIX-GT7-040: what work writes in a region stays there, so a picture going back to guest memory
// first must reach the region first too. Left for the region's next use, it was copied in over the
// shader's bytes: GT7 fills its rain layer, whose memory also holds its reflection's small mips, and
// with no rain to draw it samples the fill right away. Those mips showed as a 64 KB block of huge
// values at every frame of a pre-race screen, under a large halo. A fill or a copy gets its region
// after this; a draw or dispatch has it already, and refreshes it again when this returns true.
// SHADGT_NATIVE_WRITEBACK_REFRESH=0: as before.
bool NativeRenderer::SendWritebacksDue() {
    static const bool refresh = [] {
        const char* env = std::getenv("SHADGT_NATIVE_WRITEBACK_REFRESH");
        return !(env && env[0] == '0');
    }();
    if (!refresh || !writebacks_due) {
        return false;
    }
    GlobalBarrier(); // the pictures go back here
    return true;
}

void NativeRenderer::FlushWritebacks() {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::FlushWritebacks}; // DIAG-SGT-023
    if (!Ctx().stream.list) {
        return;
    }
    // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1): map reads from here are the flush's (shape).
    MapScope map_route{map_count, MapSetRoute, MapViaFlush};
    MapScope map_use{map_count, MapSetUse, MapShape};
    const bool churn = ChurnOn(); // FEAT-SGT-079 (SHADGT_RECORDER_B_CHURN=1): the flush's marks
    const bool fc_arm = FlushCurrentArm(); // PERF-GT7-262 (SHADGT_FLUSH_REGION_CURRENT)
    u64 fc_held = 0, fc_marked = 0;
    // FEAT-SGT-079 (SHADGT_RECORDER_B_GATE2): this context's own queue joins the shared one here;
    // pictures drawn by a later job stay queued (put back when this returns).
    std::vector<Native::ImageEntry*> held;
    struct Hints { // FEAT-SGT-079 (free27): what the queues hold once this returns (after the requeue)
        NativeRenderer& r;
        ~Hints() {
            r.wb_shared_hint = !r.writebacks.empty();
            r.merge_follow.wb_shared.store(!r.writebacks.empty(), std::memory_order_release); // after S5's count
            r.Ctx().wb_own_hint = !r.Ctx().writebacks.empty();
        }
    } hints{*this};
    struct Requeue {
        std::vector<Native::ImageEntry*>& to;
        std::vector<Native::ImageEntry*>& held;
        ~Requeue() {
            to.insert(to.end(), held.begin(), held.end());
        }
    } requeue{writebacks, held};
    if (gate_mode.load(std::memory_order_relaxed) != 0) {
        GateWritebacks(held);
    }
    if (writebacks.empty()) {
        return;
    }
    AmdGpu::RecorderParts::Scope recorder_part{AmdGpu::RecorderParts::Part::WriteBacks};
#ifndef NDEBUG // PERF-SGT-025: read only by the debug report
    struct Timed {
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        u64& total;
        ~Timed() {
            total += std::chrono::duration_cast<std::chrono::nanoseconds>(
                         std::chrono::steady_clock::now() - start)
                         .count();
        }
    } timed{.total = stats.writeback_ns}; // DIAG-188
#endif
    Stream& s = Ctx().stream;
    auto* direct = r.buffer_cache.GetDirectMemory();
    const u64 alignment = r.instance.StorageMinAlignment();
    struct DownloadCopy { vk::Buffer destination; u64 source_offset, destination_offset, size; };
    struct LinearRegionCopy { vk::Buffer source, destination; u64 source_offset, destination_offset, size; };
    struct DownloadPlan {
        Native::ImageEntry* entry;
        std::unique_ptr<Native::Rhi::Buffer> out;
        std::vector<VideoCore::DirectMemory::LeasedPart> imports;
        u64 offset;
        std::vector<DownloadCopy> scatter;
        std::vector<DownloadCopy> copies;
        std::vector<Native::LinearDownloadCopy> linear;
        std::vector<LinearRegionCopy> linear_regions;
    };
    std::vector<DownloadPlan> plans;
    try {
        plans.reserve(writebacks.size());
        for (auto* entry : writebacks) {
            const VAddr address = entry->info.guest_address;
            const u64 size = entry->info.guest_size;
            std::optional<std::vector<VideoCore::DirectMemory::LeasedPart>> parts;
            std::vector<Native::LinearDownloadCopy> linear;
            const bool chunked = size > 256_MB;
            if (chunked) {
                const auto pending = pending_linear_downloads.find(entry);
                if (pending == pending_linear_downloads.end()) continue;
                if (entry->reused.load(std::memory_order_acquire)) {
                    pending_linear_downloads.erase(pending);
                    continue;
                }
                try {
                    parts = pending->second->imports;
                    linear = pending->second->copies;
                } catch (...) {
                    pending_linear_downloads.erase(pending);
                    continue; // Optional extension: retain the prior fallback.
                }
            }
            if (!size || address > UINT64_MAX - size) {
                UNREACHABLE_MSG("native image download range overflow");
                return;
            }
            if (!chunked && (!direct || !direct->EnsureImported(address, size))) {
                // FIX-GTS-499: the game may unmap a picture's memory while its write-back is
                // pending (GT7 11-16, cold start: DIAG-132 dropped the views of 0x103f000000+
                // 0x6400000 on the unmap, then the import of a picture inside it failed and this
                // stopped the renderer). When the range is no longer mapped, or an unmap of it has
                // begun (the mapping gate holds it unavailable until the host unmap is done),
                // nothing is left to write back to: the picture's write-back is skipped, with a
                // line. A failure on mapped memory (a driver refusing the import, a limit) still
                // stops here.
                auto& gate = Common::GuestMappingWritebackGate();
                const auto token = gate.ProtocolAvailable()
                                       ? gate.Capture(address, size)
                                       : Common::MappingWritebackGate::Token{};
                const bool unmapping = token && !gate.Complete(token, [] {});
                if (direct && direct->ImportsRefused()) {
                    // FIX-SGT-254 (RyGT #148): imports are off (Wine/Proton); the picture stays
                    // in video memory and guest memory keeps what it had, as before 11-16.
                    static std::atomic<u32> refused_logged{};
                    if (refused_logged.fetch_add(1, std::memory_order_relaxed) < 8) {
                        LOG_WARNING(Render_Vulkan,
                                    "FIX-SGT-254: write-back of the picture at {:#x}+{:#x} "
                                    "skipped: host imports are off",
                                    address, size);
                    }
                    continue;
                }
                if (!unmapping && Core::RytyMemory::IsValidMapping(address, size)) {
                    UNREACHABLE_MSG("native image download import failed");
                    return;
                }
                static std::atomic<u32> logged{};
                if (logged.fetch_add(1, std::memory_order_relaxed) < 16) {
                    LOG_WARNING(Render_Vulkan,
                                "FIX-GTS-499: write-back of the picture at {:#x}+{:#x} skipped: "
                                "the game unmapped its memory",
                                address, size);
                }
                continue;
            }
            if (!chunked) parts = direct->PlanLeasedParts(address, size, alignment, 1);
            const bool direct_output = !chunked && parts && parts->size() == 1;
            if (!chunked && !direct_output) parts = direct->PlanLeasedParts(address, size, 4, 4);
            if (!parts) {
                UNREACHABLE_MSG("native image download import coverage or alignment failed");
                return;
            }
            const auto make_scatter = [&] {
                return device->CreateBuffer({.size = size,
                    .usage = Native::Rhi::BufferUsageStorage | Native::Rhi::BufferUsageTransferSrc |
                             Native::Rhi::BufferUsageTransferDst,
                    .memory = Native::Rhi::MemoryKind::DeviceLocal, .name = "native image download scatter"});
            };
            auto out = chunked ? nullptr : direct_output ? device->WrapBuffer(
                reinterpret_cast<u64>(static_cast<VkBuffer>(parts->front().buffer)), parts->front().view_size)
                : make_scatter();
            if (!out && !chunked && !direct_output) {
                RelieveDeviceMemory(); // FIX-SGT-140: the submitted work frees what it held
                out = make_scatter();
            }
            if (!out && !chunked && !direct_output) {
                // FIX-SGT-140 (RyGT #103): device memory ran out. Nothing is recorded for the
                // picture yet: its write-back is left out (guest memory keeps what it had until
                // the picture is drawn and goes back again), not the renderer stopped.
                static std::atomic<u32> logged{};
                if (OutOfMemoryLogDue(logged)) {
                    LOG_WARNING(Render_Vulkan,
                                "FIX-SGT-140: write-back of the picture at {:#x}+{:#x} skipped: "
                                "no device memory for its scatter buffer",
                                address, size);
                }
                continue;
            }
            if (!out && !chunked) {
                UNREACHABLE_MSG("native image download wrapper allocation failed");
                return;
            }
            const u64 offset = direct_output ? parts->front().view_offset : 0;
            DownloadPlan plan{entry, std::move(out), std::move(*parts), offset, {}, {},
                              std::move(linear), {}};
            if (!direct_output && !chunked) {
                for (const auto& part : plan.imports)
                    plan.scatter.push_back({part.buffer, part.range_offset, part.view_offset, part.size});
            }
            bool valid_linear_regions = true;
            // PERF-SGT-031: only the regions over what is copied (the picture's range, or its
            // rows when chunked), not every region, in the same order.
            VAddr plan_lo = address, plan_hi = address + size;
            if (chunked) {
                const u64 texel_bytes = entry->info.num_bits / 8;
                plan_lo = ~VAddr{0};
                plan_hi = 0;
                for (const auto& copy : plan.linear) {
                    if (copy.height == 0) continue;
                    const VAddr first = address + copy.range_offset;
                    const VAddr last = first + u64(copy.height - 1) * copy.pitch * texel_bytes +
                                       u64(copy.width) * texel_bytes;
                    plan_lo = std::min(plan_lo, first);
                    plan_hi = std::max(plan_hi, last);
                }
            }
            // FEAT-SGT-079 (S13): no walk (and no lookup) for an empty plan, as before.
            for (auto it = plan_lo < plan_hi ? RegionsFrom(plan_lo, plan_hi) : RegionCursor{.it = regions.end(), .last = regions.end()};
                 it.More(); it.Next()) {
                Region& region = *it;
                if (chunked) {
                    const u64 texel_bytes = entry->info.num_bits / 8;
                    for (const auto& copy : plan.linear) for (u32 row = 0; row < copy.height; ++row) {
                        const VAddr from = address + copy.range_offset + u64(row) * copy.pitch * texel_bytes;
                        const VAddr to = from + u64(copy.width) * texel_bytes;
                        const VAddr begin = std::max(from, region.begin), end = std::min(to, region.end);
                        if (begin >= end) continue;
                        const u64 src = copy.buffer_offset + u64(row) * copy.pitch * texel_bytes + begin - from;
                        const u64 dst = begin - region.begin;
                        if ((src | dst | (end - begin)) & 3u) {
                            valid_linear_regions = false;
                            break;
                        }
                        const vk::Buffer source = plan.imports[copy.part].buffer;
                        const vk::Buffer destination{Handle<VkBuffer_T>(region.buffer->NativeHandle())};
                        if (!plan.linear_regions.empty()) {
                            auto& last = plan.linear_regions.back();
                            if (last.source == source && last.destination == destination &&
                                last.source_offset + last.size == src &&
                                last.destination_offset + last.size == dst) {
                                last.size += end - begin;
                                continue;
                            }
                        }
                        plan.linear_regions.push_back({source, destination, src, dst, end - begin});
                    }
                    if (!valid_linear_regions) break;
                    continue;
                }
                const VAddr begin = std::max(address, region.begin);
                const VAddr end = std::min(address + size, region.end);
                if (begin >= end) continue;
                const u64 src = offset + begin - address;
                const u64 dst = begin - region.begin;
                if (src % 4 || dst % 4 || (end - begin) % 4) {
                    UNREACHABLE_MSG("native image download region copy is unaligned");
                    return;
                }
                plan.copies.push_back({vk::Buffer{Handle<VkBuffer_T>(region.buffer->NativeHandle())},
                                       src, dst, end - begin});
            }
            if (chunked) {
                pending_linear_downloads.erase(entry);
                if (!valid_linear_regions || entry->reused.load(std::memory_order_acquire)) continue;
            }
            plans.push_back(std::move(plan));
        }
        Native::ReserveAdditional(s.keep, plans.size());
        size_t lease_count = 0;
        for (const auto& plan : plans) lease_count += plan.imports.size();
        Native::ReserveAdditional(s.imported_view_leases, lease_count);
    } catch (...) {
        UNREACHABLE_MSG("native image download preflight allocation failed");
        return;
    }
    static const bool batched = [] {
        const char* env = std::getenv("SHADGT_NATIVE_WRITEBACK_BATCH");
        return !(env && env[0] == '0');
    }();
    Native::DownloadBatch batch;
    std::vector<std::pair<VAddr, VAddr>> batch_ranges;
    try { batch_ranges.reserve(plans.size()); }
    catch (...) { UNREACHABLE_MSG("native image download batch planning failed"); }
    bool use_batch = false;
    if (batched) {
        const u64 step_alignment = std::max<u64>(alignment, 256);
        u64 bytes = 0;
        for (const auto& plan : plans) {
            const auto& info = plan.entry->info;
            if (!info.props.is_tiled && !info.props.is_bgr_packed_float) continue;
            bytes += 2 * Common::AlignUp(u64(info.guest_size), step_alignment);
        }
        use_batch = bytes != 0 && registry->BeginDownloads(batch, bytes, alignment);
    }
    // PERF-GTS-462: the copies of a picture's downloaded bytes into guest memory and the regions
    // over it wait until the batch is finished, for all the pictures of the batch together: one
    // FinishDownloads (3 barriers, the re-tiling dispatches) and one barrier, instead of those for
    // each picture (~85 a frame in GT Sport's garage, each draining the GPU: DIAG-GTS-460). A
    // picture overlapping one whose copies wait flushes them first, so overlapping pictures keep
    // their order. SHADGT_NATIVE_WRITEBACK_COPY_EACH=1: each picture's copies at once, as before.
    static const bool copy_each = [] {
        const char* env = std::getenv("SHADGT_NATIVE_WRITEBACK_COPY_EACH");
        return env && env[0] == '1';
    }();
    struct DeferredCopies {
        vk::Buffer out;
        std::vector<DownloadCopy> scatter;
        std::vector<DownloadCopy> copies;
        /// PERF-SGT-179: where the same bytes lie in video memory (the batch's scratch buffer),
        /// and the offset to add to a copy's source offset there.
        vk::Buffer video{};
        u64 video_delta = 0;
    };
    // PERF-SGT-179 (SHADGT_WRITEBACK_REGION_FROM_VIDEO=1, off by default): the regions over a
    // re-tiled picture get its bytes from the batch's scratch buffer in video memory, where the
    // re-tiling left them, not from guest memory right after they were written there.
    static const bool from_video = [] {
        const char* env = std::getenv("SHADGT_WRITEBACK_REGION_FROM_VIDEO");
        return !(env && env[0] == '0' && env[1] == 0);
    }();
    std::vector<DeferredCopies> deferred;
    std::vector<std::pair<VAddr, VAddr>> deferred_ranges;
    // FEAT-SGT-079 (S5): the pictures whose copies this flush recorded, for the marker after them.
    const bool s5 = s5_books.load(std::memory_order_relaxed) != nullptr;
    std::vector<u64> s5_copied;
    // PERF-SGT-449: the re-tiling's closing barrier (transfer to transfer and host) is left out
    // when a wider one comes straight after it: the region copies' (all writes to transfer) or,
    // at the flush's end, the closing full barrier, which then takes in the host too. ~20 a
    // frame in GT7 races. SHADGT_NATIVE_MERGE_WRITEBACK_BARRIERS=0 records each, as before.
    static const bool merge_barriers = [] {
        const char* env = std::getenv("SHADGT_NATIVE_MERGE_WRITEBACK_BARRIERS");
        return !(env && env[0] == '0');
    }();
    const auto flush_deferred = [&](bool last = false) {
        if (use_batch) {
            registry->FinishDownloads(*s.list, batch,
                                      !(merge_barriers && (last || !deferred.empty())));
            batch_ranges.clear();
        }
        if (deferred.empty()) return;
        // Image writes are authoritative for their entire byte range. A CPU-page
        // delta cannot represent them: its saved baseline can already contain the
        // same image bytes while an older native region contains something else.
        // Order the image downloads before copying their exact overlap into each region.
        const vk::MemoryBarrier2 downloaded{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .dstAccessMask = vk::AccessFlagBits2::eTransferRead |
                             vk::AccessFlagBits2::eTransferWrite,
        };
        s.cmd.pipelineBarrier2(vk::DependencyInfo{
            .memoryBarrierCount = 1,
            .pMemoryBarriers = &downloaded,
        });
        for (const auto& d : deferred) {
            for (const auto& copy : d.scatter)
                s.cmd.copyBuffer(d.out, copy.destination,
                                 vk::BufferCopy{.srcOffset = copy.source_offset,
                                                .dstOffset = copy.destination_offset, .size = copy.size});
            for (const auto& copy : d.copies) {
                s.cmd.copyBuffer(d.video ? d.video : d.out, copy.destination,
                                 vk::BufferCopy{.srcOffset = copy.source_offset + (d.video ? d.video_delta : 0),
                                                .dstOffset = copy.destination_offset, .size = copy.size});
            }
        }
        deferred.clear();
        deferred_ranges.clear();
    };
    const auto overlaps = [](const std::vector<std::pair<VAddr, VAddr>>& ranges, VAddr address,
                             u64 size) {
        return std::ranges::any_of(ranges, [&](const auto& range) {
            return address < range.second && range.first < address + size;
        });
    };
    for (auto& plan : plans) {
        auto* entry = plan.entry;
        const VAddr address = entry->info.guest_address;
        const u64 size = entry->info.guest_size;
        SnapshotLease::MarkUnsafe(address, size, 16);
        NoteGpuWrite(frame, address, size); // PERF-SGT-247
        DropGathers(address, size);         // FIX-SGT-282
        if (overlaps(deferred_ranges, address, size)) {
            flush_deferred();
        } else if (use_batch && overlaps(batch_ranges, address, size)) {
            registry->FinishDownloads(*s.list, batch);
            batch_ranges.clear();
        }
        if (!plan.linear.empty()) {
            if (entry->reused.load(std::memory_order_acquire)) continue;
            flush_deferred();
            // Capacity was reserved for all plans above. Transfer ownership before
            // the first command, including when later metadata allocation fails.
            Native::TransferLinearDownloadLeases(s.imported_view_leases, plan.imports);
            const vk::Image image{Handle<VkImage_T>(entry->image->NativeHandle())};
            for (const auto& copy : plan.linear) {
                const vk::BufferImageCopy region{
                    .bufferOffset = copy.buffer_offset,
                    .bufferRowLength = copy.pitch,
                    .imageSubresource = {vk::ImageAspectFlagBits::eColor, copy.mip, copy.layer, 1},
                    .imageOffset = {s32(copy.x), s32(copy.y), 0},
                    .imageExtent = {copy.width, copy.height, 1},
                };
                s.cmd.copyImageToBuffer(image, vk::ImageLayout::eGeneral,
                                        plan.imports[copy.part].buffer, region);
            }
            if (!plan.linear_regions.empty()) {
                const vk::MemoryBarrier2 copied{
                    .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
                    .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
                    .dstAccessMask = vk::AccessFlagBits2::eTransferRead};
                s.cmd.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &copied});
                for (const auto& copy : plan.linear_regions)
                    s.cmd.copyBuffer(copy.source, copy.destination,
                        vk::BufferCopy{copy.source_offset, copy.destination_offset, copy.size});
            }
            s.list->Barrier(Native::Rhi::ScopeTransfer, Native::Rhi::ScopeTransfer |
                            Native::Rhi::ScopeCompute | Native::Rhi::ScopeHost);
            // Only pixels were copied: do not mark guest padding as downloaded.
            const u64 texel_bytes = entry->info.num_bits / 8;
            // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1): the marks, handed on with no lock held.
            std::vector<VAddr> map_region_pages, map_mirror_pages;
            std::vector<std::array<VAddr, 3>> map_marks;
            std::vector<VAddr> churn_region, churn_mirror; // FEAT-SGT-079 (SHADGT_RECORDER_B_CHURN=1)
            u64 churn_remarks = 0;
            MapReadStructure(address, address + size);
            try {
              std::scoped_lock books{write_books_mutex}; // FEAT-SGT-079: before region_dirty_mutex
              {
                std::scoped_lock lock{region_dirty_mutex};
                for (const auto& copy : plan.linear) for (u32 row = 0; row < copy.height; ++row) {
                    const VAddr from = address + copy.range_offset + u64(row) * copy.pitch * texel_bytes;
                    const VAddr to = from + u64(copy.width) * texel_bytes;
                    for (auto it = RegionsFrom(from, to); // PERF-SGT-031, FEAT-SGT-079 (S13)
                         it.More(); it.Next()) {
                        Region& region = *it;
                        const VAddr begin = std::max(from, region.begin), end = std::min(to, region.end);
                        for (VAddr page = Common::AlignDown(begin, 4096); begin < end && page < end; page += 4096) {
                            if (churn) { // FEAT-SGT-079 (CHURN): already pending from an earlier mark
                                churn_region.push_back(page);
                                churn_remarks += downloaded_ranges.contains(page) ? 1 : 0;
                            }
                            region.MarkDownloadPage(page, dedup_download_pages);
                            diag_region_marks[3].fetch_add(1, std::memory_order_relaxed); // DIAG-GTS-411
                            Native::AddPageDownloadRange(downloaded_ranges[page], std::max(begin, page),
                                                         std::min(end, page + 4096));
                            if (map_count) { // FEAT-SGT-079
                                map_region_pages.push_back(page);
                                map_marks.push_back({page, std::max(begin, page), std::min(end, page + 4096)});
                            }
                        }
                    }
                }
              }
                for (const auto& copy : plan.linear) for (u32 row = 0; row < copy.height; ++row) {
                    const VAddr from = address + copy.range_offset + u64(row) * copy.pitch * texel_bytes;
                    const VAddr to = from + u64(copy.width) * texel_bytes;
                    for (auto it = FirstMirror(from); it != mirrors.end() && it->second.begin < to; ++it) {
                        Mirror& mirror = it->second;
                        for (VAddr page = Common::AlignDown(std::max(from, mirror.begin), 4096);
                             page < std::min(to, mirror.end); page += 4096) {
                            mirror.dirty_pages.push_back(page);
                            if (map_count) map_mirror_pages.push_back(page); // FEAT-SGT-079
                            if (churn) churn_mirror.push_back(page); // FEAT-SGT-079 (CHURN)
                        }
                        mirror.dirty_any.Set(!mirror.dirty_pages.empty()); // FEAT-SGT-079
                    }
                }
            } catch (...) {
                // The command stream is already mutated and cannot safely be resumed.
                std::terminate();
            }
            if (map_count) { // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1)
                MapDownloadsSet(std::move(map_marks));
                MapPagesSet(MapRegionDirty, std::move(map_region_pages));
                MapPagesSet(MapMirrorDirty, std::move(map_mirror_pages));
            }
            if (churn) { // FEAT-SGT-079 (SHADGT_RECORDER_B_CHURN=1)
                ChurnMarks(false, true, churn_region);
                ChurnMarks(true, true, churn_mirror);
                ChurnPicture(address, size, churn_region.size(), churn_mirror.size(), churn_remarks);
            }
            NATIVE_DIAGNOSTIC(++stats.writebacks);
            if (s5) s5_copied.push_back(S5Id(entry)); // FEAT-SGT-079 (S5)
            continue;
        }
        // FIX-SGT-140 (RyGT #103): what RecordDownload makes (the tiling parameters, a 64 KB
        // allocation, and unbatched its scratch) is made here, before anything is recorded for
        // the picture. With device memory gone it stopped the renderer ("native image download
        // recording failed"); now, after a wait for the submitted work, the write-back is left
        // out for this time.
        const auto prepared = [&] {
            return !DiagForcedOutOfMemory() && registry->PrepareDownload(*entry, use_batch);
        };
        bool ready = prepared();
        if (!ready) {
            RelieveDeviceMemory();
            ready = prepared();
        }
        if (!ready) {
            static std::atomic<u32> logged{};
            if (OutOfMemoryLogDue(logged)) {
                LOG_WARNING(Render_Vulkan,
                            "FIX-SGT-140: write-back of the picture at {:#x}+{:#x} skipped: "
                            "no device memory for its tiling buffers",
                            address, size);
            }
            Native::Rhi::g_device_memory_pressure.store(true, std::memory_order_relaxed);
            s.keep.push_back(std::move(plan.out));
            for (auto& part : plan.imports) s.imported_view_leases.push_back(std::move(part.lease));
            continue;
        }
        if (!plan.scatter.empty()) {
            const vk::Buffer scratch{Handle<VkBuffer_T>(plan.out->NativeHandle())};
            for (const auto& part : plan.imports)
                s.cmd.copyBuffer(part.buffer, scratch,
                    vk::BufferCopy{.srcOffset = part.view_offset, .dstOffset = part.range_offset,
                                   .size = part.size});
            const vk::MemoryBarrier2 copied{
                .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite};
            s.cmd.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &copied});
        }
        const size_t tilings_before = batch.tilings.size();
        // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1): the marks, handed on with no lock held.
        std::vector<VAddr> map_region_pages, map_mirror_pages;
        std::vector<std::array<VAddr, 3>> map_marks;
        std::vector<VAddr> churn_region, churn_mirror; // FEAT-SGT-079 (SHADGT_RECORDER_B_CHURN=1)
        u64 churn_remarks = 0;
        // PERF-GT7-262 (SHADGT_FLUSH_REGION_CURRENT): the region copies of this picture (recorded
        // in this list by flush_deferred, after its download), by destination buffer and bytes.
        struct FlushCover { vk::Buffer buffer; u64 first, end; };
        std::vector<FlushCover> fc_cover;
        if (registry->RecordDownload(*s.list, *entry, *plan.out, plan.offset,
                                     use_batch ? &batch : nullptr)) {
            // PERF-SGT-179: re-tiled in the batch's scratch buffer: its bytes are there too.
            vk::Buffer in_video{};
            u64 in_video_delta = 0;
            if (from_video && use_batch && batch.scratch && batch.tilings.size() == tilings_before + 1 &&
                batch.tilings.back().out == plan.out.get() &&
                batch.tilings.back().out_offset == plan.offset) {
                in_video = vk::Buffer{Handle<VkBuffer_T>(batch.scratch->NativeHandle())};
                in_video_delta = batch.tilings.back().tiled_offset - plan.offset;
            }
            batch_ranges.emplace_back(address, address + size);
            NATIVE_DIAGNOSTIC(++stats.writebacks);
            if (s5) s5_copied.push_back(S5Id(entry)); // FEAT-SGT-079 (S5)
            if (!plan.scatter.empty() || !plan.copies.empty()) {
                // GTS consumes the downloaded bytes in its native region. They are copied in
                // once the batch is finished (PERF-GTS-462: for the whole batch at once).
                try {
                    if (fc_arm) { // PERF-GT7-262: before the copies are handed on
                        for (const auto& copy : plan.copies)
                            fc_cover.push_back({copy.destination, copy.destination_offset,
                                                copy.destination_offset + copy.size});
                    }
                    deferred.push_back({vk::Buffer{Handle<VkBuffer_T>(plan.out->NativeHandle())},
                                        std::move(plan.scatter), std::move(plan.copies), in_video,
                                        in_video_delta});
                    deferred_ranges.emplace_back(address, address + size);
                } catch (...) {
                    std::terminate(); // the command stream is already mutated
                }
                if (copy_each) flush_deferred();
            }
            MapReadStructure(address, address + size); // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1)
            // NAT-146: regions over the picture's memory copy it in before their next use.
            std::scoped_lock books{write_books_mutex}; // FEAT-SGT-079: before region_dirty_mutex
            if (RegionOver(address, size)) {
                std::scoped_lock lock{region_dirty_mutex};
                for (auto it = RegionsFrom(address, address + size); // PERF-SGT-031, FEAT-SGT-079 (S13)
                     it.More(); it.Next()) {
                    Region& region = *it;
                    const VAddr from = std::max(address, region.begin);
                    const VAddr to = std::min(address + size, region.end);
                    // PERF-GT7-262 (SHADGT_FLUSH_REGION_CURRENT): a page wholly in the picture whose
                    // bytes this flush's region copy wrote into this region's buffer is not
                    // marked: its mark is held (see flush_current_pages). Pages part-covered, and
                    // pictures with no region copy (chunked, imports refused, skipped), as before.
                    const vk::Buffer fc_buffer = fc_cover.empty() ? vk::Buffer{}
                        : vk::Buffer{Handle<VkBuffer_T>(region.buffer->NativeHandle())};
                    for (VAddr page = Common::AlignDown(from, 4096); from < to && page < to; page += 4096) {
                        if (fc_buffer && page >= from && page + 4096 <= to &&
                            std::ranges::any_of(fc_cover, [&](const FlushCover& c) {
                                return c.buffer == fc_buffer && c.first <= page - region.begin &&
                                       page - region.begin + 4096 <= c.end;
                            })) {
                            flush_current_pages.insert(page);
                            region.flush_current_any.Set(true);
                            ++fc_held;
                            continue;
                        }
                        if (fc_arm) ++fc_marked;
                        if (churn) { // FEAT-SGT-079 (CHURN): already pending from an earlier mark
                            churn_region.push_back(page);
                            churn_remarks += downloaded_ranges.contains(page) ? 1 : 0;
                        }
                        region.MarkDownloadPage(page, dedup_download_pages);
                        diag_region_marks[4].fetch_add(1, std::memory_order_relaxed); // DIAG-GTS-411
                        Native::AddPageDownloadRange(downloaded_ranges[page], std::max(from, page),
                                                     std::min(to, page + 4096));
                        if (map_count) { // FEAT-SGT-079
                            map_region_pages.push_back(page);
                            map_marks.push_back({page, std::max(from, page), std::min(to, page + 4096)});
                        }
                    }
                }
            }
            // NAT-150: so do mirrors.
            for (auto it = FirstMirror(address);
                 it != mirrors.end() && it->second.begin < address + size; ++it) {
                Mirror& mirror = it->second;
                for (VAddr page = Common::AlignDown(std::max<VAddr>(address, mirror.begin), 4096);
                     page < std::min<VAddr>(address + size, mirror.end); page += 4096) {
                    mirror.dirty_pages.push_back(page);
                    if (map_count) map_mirror_pages.push_back(page); // FEAT-SGT-079
                    if (churn) churn_mirror.push_back(page); // FEAT-SGT-079 (CHURN)
                }
                mirror.dirty_any.Set(!mirror.dirty_pages.empty()); // FEAT-SGT-079
            }
        } else {
            UNREACHABLE_MSG("native image download recording failed");
        }
        if (map_count) { // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1): the books' lock is released
            MapDownloadsSet(std::move(map_marks));
            MapPagesSet(MapRegionDirty, std::move(map_region_pages));
            MapPagesSet(MapMirrorDirty, std::move(map_mirror_pages));
        }
        if (churn) { // FEAT-SGT-079 (SHADGT_RECORDER_B_CHURN=1)
            ChurnMarks(false, true, churn_region);
            ChurnMarks(true, true, churn_mirror);
            ChurnPicture(address, size, churn_region.size(), churn_mirror.size(), churn_remarks);
        }
        s.keep.push_back(std::move(plan.out));
        for (auto& part : plan.imports) s.imported_view_leases.push_back(std::move(part.lease));
    }
    if (fc_held | fc_marked) FlushCurrentCount(fc_held, fc_marked); // PERF-GT7-262
    flush_deferred(true);
    if (!s5_copied.empty()) { // FEAT-SGT-079 (S5): after the copies, in this list
        S5Mark(s, {.kind = S5WbCopied, .frame = frame, .list = std::move(s5_copied)});
    }
    writebacks.clear();
    writebacks_due = false;
    s.pipelines.Invalidate(); // the re-tiling binds its own pipeline
    ForgetBindings(s);            // OPT-014: and its own bindings
    // What reads guest memory next (shaders, the CPU after the GPU) sees the pictures.
    // PERF-SGT-449: and the CPU, after the submission, sees what the copies wrote.
    const vk::PipelineStageFlags2 host_stage =
        merge_barriers ? vk::PipelineStageFlagBits2::eHost : vk::PipelineStageFlags2{};
    const vk::AccessFlags2 host_access = merge_barriers
        ? vk::AccessFlagBits2::eHostRead | vk::AccessFlagBits2::eHostWrite
        : vk::AccessFlags2{};
    const vk::MemoryBarrier2 barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands | host_stage,
        .dstAccessMask =
            vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite | host_access,
    };
    s.cmd.pipelineBarrier2(vk::DependencyInfo{
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &barrier,
    });
    if (merge_barriers) {
        // PERF-SGT-449: a full barrier too; a GlobalBarrier straight after it has nothing to
        // order (PERF-SGT-447).
        CommandRing* const ring = s.cmd.Ring();
        s.full_barrier_ring = ring;
        if (ring) s.full_barrier_mark = ring->Recorded();
    }
}

void NativeRenderer::PrepareImages(std::span<const Native::ImageEntry* const> sampled,
                                   std::span<const Native::ImageEntry* const> stored) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::PrepareImages}; // DIAG-SGT-023
    AmdGpu::RecorderParts::Scope part{AmdGpu::RecorderParts::Part::Uploads}; // DIAG-GT7-005
    Native::SlowCallTrace<6> trace{t_timed, "prepare-images",
        {"pending-init-lock", "pending-upload-lock", "end-rendering", "initialize", "global-barrier", "uploads"}};
    const bool init = InitsPending(Ctx().stream); // FEAT-SGT-079 (S6): see there
    trace.Next(1);
    registry->SetUploadFrame(frame); // PERF-GTS-384
    // FEAT-SGT-079: the books below take the pictures as one list, made only when they ask.
    const bool s5 = s5_books.load(std::memory_order_relaxed) != nullptr; // FEAT-SGT-079 (S5)
    boost::container::small_vector<const Native::ImageEntry*, 64> bound;
    const auto all_bound = [&]() -> std::span<const Native::ImageEntry* const> {
        if (bound.empty()) {
            bound.insert(bound.end(), sampled.begin(), sampled.end());
            bound.insert(bound.end(), stored.begin(), stored.end());
        }
        return {bound.data(), bound.size()};
    };
    const auto tickets_open = [] {
        return Native::ImageRegistry::s7_open_tickets.load(std::memory_order_acquire) != 0;
    };
    if (S8() && Native::ImageRegistry::s8_waiting.load(std::memory_order_acquire) != 0) [[unlikely]] {
        S8Uses(all_bound()); // FEAT-SGT-079 (S8): the sequencer's way back first
    }
    // PERF-SGT-467
    const auto stale = [&](const Native::ImageEntry* entry) {
        return entry && entry->from_cpu && registry->UploadDue(*entry);
    };
    const bool uploads = std::ranges::any_of(sampled, stale) ||
                         std::ranges::any_of(stored, stale) || registry->HasPendingUploads();
    std::vector<std::shared_ptr<Native::UploadTicket>> s7_open; // FEAT-SGT-079 (S7)
    // Whether one of these pictures has an open ticket (another recorder's upload, not run yet). Looked at
    // after `uploads`, as the ticket is taken after the picture's stale mark is.
    const auto ticket_on = [](const Native::ImageEntry* entry) {
        return entry && entry->s7_open.load(std::memory_order_acquire);
    };
    const bool ticket_here = s5 && tickets_open() && (std::ranges::any_of(sampled, ticket_on) ||
                                                      std::ranges::any_of(stored, ticket_on));
    if (s5 && S7()) [[unlikely]] {
        S7Collect(Ctx().stream, ticket_here ? all_bound() : std::span<const Native::ImageEntry* const>{}, s7_open);
    }
    if (!init && !uploads && s7_open.empty()) {
        if (s5 && (ticket_here || S5UseMarksOn())) [[unlikely]] S5Uses(Ctx().stream, all_bound());
        return;
    }
    Native::LockTime::NoteFreeRead(Native::LockTime::FreePrepareWork); // FEAT-SGT-079 (free1)
    GateNote(GateSite::Images); // FEAT-SGT-079: device-wide queues, recorded by who comes first
    if (ahead_books) { // FEAT-SGT-079 (counted in turn): init is known at the start, uploads not
        if (init) AheadNote(AheadImageInit);
        if (uploads) AheadNote(AheadUploads);
    }
    Stream& s = Ctx().stream;
    trace.Next(2);
    EndRendering();
    std::vector<u64> s5_inited; // FEAT-SGT-079 (S5)
    if (init) {
        trace.Next(3);
        RecordInits(s, S6Images, s5 ? &s5_inited : nullptr); // FEAT-SGT-079 (S6)
    }
    if (uploads) {
        trace.Next(4);
        GlobalBarrier(); // NAT-107: uploads read guest memory as earlier GPU work left it
        trace.Next(5);
        boost::container::small_vector<const Native::ImageEntry*, 32> both;
        auto bound = sampled.empty() ? stored : sampled;
        if (!sampled.empty() && !stored.empty()) {
            both.insert(both.end(), sampled.begin(), sampled.end());
            both.insert(both.end(), stored.begin(), stored.end());
            bound = {both.data(), both.size()};
        }
        registry->RecordUploads(
            *s.list,
            std::span<Native::ImageEntry* const>{
                const_cast<Native::ImageEntry* const*>(bound.data()), bound.size()}, // PERF-109
            t_timed);
        s.pipelines.Invalidate(); // the uploads bind their own pipelines
        ForgetBindings(s);            // OPT-014: and their own bindings
    }
    if (!s7_open.empty() && s.cmd.Ring()) { // FEAT-SGT-079 (S7): open tickets' points, before the work
        for (auto& ticket : s7_open) {
            if (std::ranges::find(s.s7_pointed, ticket) == s.s7_pointed.end()) S7Point(s, std::move(ticket), false);
        }
        s.pipelines.Invalidate(); // the command thread may bind the untiling pipeline here
        ForgetBindings(s);
    }
    if (s5) [[unlikely]] { // FEAT-SGT-079 (S5): after the inits and uploads, before the work
        S5Inited(s, s5_inited);
        S5Uploaded(s);
        S5Uses(s, all_bound());
    }
}

// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=5, S5): the books of uploads, image inits and
// write-backs kept by the command thread. A recorder puts a marker into its own ring right after
// the commands of an upload, an init or a write-back copy (and where a deferred picture is queued
// or pulled forward, and before a work that binds a picture whose upload or init the command
// thread has not met yet); the command thread runs the markers as it replays the rings, so in GPU
// order. It decides nothing the recorder records yet: what it would place elsewhere is counted,
// and the checks read the order it really replayed. Recorders read two tables it writes as hints
// only (a stale hint costs one marker more or less, never a wrong count).
struct NativeRenderer::S5Books {
    static constexpr u64 TableSize = u64{1} << 16;
    std::array<std::atomic<u64>, S5Kinds> written{}, run{};
    std::atomic<u64> no_list{0}, no_ring{0};
    /// Picture number << 24 | its upload met last (command thread); images whose init a recorder
    /// noted, and whose init the command thread met (by native handle).
    std::unique_ptr<std::atomic<u64>[]> upload_met{new std::atomic<u64>[TableSize]{}};
    std::unique_ptr<std::atomic<u64>[]> init_noted{new std::atomic<u64>[TableSize]{}};
    std::unique_ptr<std::atomic<u64>[]> init_met{new std::atomic<u64>[TableSize]{}};
    Scheduler::MergeFollow* follow = nullptr;
    /// Command thread only.
    struct Upload {
        u64 serial = 0, key = 0;
        u64 early_serial = 0, early_key = 0; ///< a use met before this upload
        u32 owner = 0;
    };
    std::unordered_map<u64, Upload> uploads;
    std::unordered_set<u64> inited;
    struct Deferred {
        u64 id = 0, key = 0, frame = 0;
        u32 owner = 0;
    };
    std::map<std::pair<u64, u64>, Deferred> deferred; ///< by guest address and size, as frame_writebacks
    u64 frame = 0;
    std::atomic<u64> upload_differs{0}, upload_again{0}, use_early{0}, init_early{0}, no_job{0};
    std::atomic<u64> wb_differs{0}, wb_dedup{0}, wb_replaced{0}, wb_pulled{0}, wb_frame_end{0};
    std::atomic<u64> wb_copied_deferred{0}, frame_back{0}, ct_ns{0};
    /// FEAT-SGT-079 (S6): points a recorder left (where it would have recorded inits, or found
    /// some queued), run by the command thread; inits it recorded; inits left on a recorder.
    std::atomic<u64> s6_points{0}, s6_extra{0}, s6_run{0}, s6_empty{0}, s6_inits{0}, s6_ct_ns{0};
    std::array<std::atomic<u64>, S6Paths> s6_left{}, s6_left_inits{};
    /// Against the shadow (where the recorder would have put each init): the same point, an
    /// earlier one (the command thread met it first), a later one (must be 0); twice (must be 0).
    std::atomic<u64> s6_same{0}, s6_earlier{0}, s6_later{0}, s6_twice{0}, s6_unmatched{0};
    /// Command thread only: init numbers recorded, and those met on one side only so far.
    std::unordered_set<u64> s6_numbers, s6_real_first, s6_would_first;
    /// FEAT-SGT-079 (S7): points left (at the snapshot, at another user), run; tickets settled:
    /// uploaded (bytes), replaced by a later upload (bytes not uploaded); settled at the
    /// snapshot's point or an earlier one, or after it (must be 0); settled twice (must be 0);
    /// recorders' uploads noted, and tickets they cancelled (no point could go); points after the
    /// settle; settled in all (never reset, against the tickets made).
    std::array<std::atomic<u64>, 2> s7_points{};
    std::atomic<u64> s7_run{0}, s7_uploaded{0}, s7_uploaded_bytes{0}, s7_replaced{0};
    std::atomic<u64> s7_unused_bytes{0}, s7_same{0}, s7_earlier{0}, s7_later{0};
    std::atomic<u64> s7_twice{0}, s7_marks{0}, s7_cancelled{0}, s7_after{0}, s7_ct_ns{0};
    std::atomic<u64> s7_given_up{0}, s7_into_held{0}; ///< FEAT-SGT-079 (free25c)
    std::atomic<u64> s7_late{0}; ///< FEAT-SGT-079 (free28): points left by S5Uses for tickets S7Collect had not seen
    std::atomic<u64> s7_settled_all{0};
    /// Command thread only: per picture, the last upload it knows of.
    struct S7Book {
        u64 gen = 0;
        u64 hash = 0, epoch = 0; ///< FEAT-SGT-079 (S8): its bytes' hash (0: not known), epoch
    };
    /// FEAT-SGT-079 (S8): the sequencer decides whether a candidate is due. Due (recorded), not
    /// due (same bytes as its last upload; replaced or cancelled), each against the old recorder
    /// rule; discarded candidates (hashes), their snapshots and bytes; hash-only candidates found
    /// due (handed back stale); uses the recorder skipped; time (ns).
    bool s8 = false;
    std::atomic<u64> s8_due{0}, s8_same{0}, s8_gone{0}, s8_due_old_not{0}, s8_same_old_due{0};
    std::atomic<u64> s8_gone_old_due{0}, s8_discards{0}, s8_discard_snaps{0}, s8_discard_bytes{0};
    std::atomic<u64> s8_back{0}, s8_skipped{0}, s8_ns{0};

    void S8Discard(const Native::UploadTicket& t) {
        s8_discards.fetch_add(1, std::memory_order_relaxed);
        if (t.staging) {
            s8_discard_snaps.fetch_add(1, std::memory_order_relaxed);
            s8_discard_bytes.fetch_add(t.size, std::memory_order_relaxed);
        }
    }
    std::unordered_map<u64, S7Book> s7_book;

    void Advance(u64 f) {
        if (f > frame) { // the frame ended: what is still deferred goes back at its end
            if (frame != 0) wb_frame_end.fetch_add(deferred.size(), std::memory_order_relaxed);
            deferred.clear();
            frame = f;
        } else if (f < frame) {
            frame_back.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void Run(const S5Note& n) {
        const auto from = std::chrono::steady_clock::now();
        run[n.kind].fetch_add(1, std::memory_order_relaxed);
        switch (n.kind) {
        case S5UploadDone: {
            Upload& u = uploads[n.id];
            if (n.a <= u.serial) { // what the book would skip: this content is there already
                upload_again.fetch_add(1, std::memory_order_relaxed);
                break;
            }
            if (u.early_serial != 0 && u.early_serial <= n.a) {
                // A user of this upload ran before it; the book would place it at that user.
                if (u.early_key != 0 && n.key != 0 && u.early_key < n.key) {
                    upload_differs.fetch_add(1, std::memory_order_relaxed);
                }
                u.early_serial = u.early_key = 0;
            }
            u.serial = n.a;
            u.key = n.key;
            u.owner = n.owner;
            upload_met[n.id & (TableSize - 1)].store(n.id << 24 | (n.a & 0xffffff), std::memory_order_relaxed);
            break;
        }
        case S5UploadUse: {
            Upload& u = uploads[n.id];
            if (u.serial < n.a) {
                // Check: the recorder saw this upload recorded before this work, and this work
                // replays before it.
                use_early.fetch_add(1, std::memory_order_relaxed);
                u.early_serial = std::max(u.early_serial, n.a);
                if (n.key != 0 && (u.early_key == 0 || n.key < u.early_key)) u.early_key = n.key;
            } else if (u.serial == n.a) {
                if (n.key == 0 || u.key == 0) {
                    no_job.fetch_add(1, std::memory_order_relaxed);
                } else if (n.key < u.key) { // job order puts the upload at this user
                    upload_differs.fetch_add(1, std::memory_order_relaxed);
                }
            }
            break;
        }
        case S5InitDone:
            if (inited.size() > (u64{1} << 20)) inited.clear(); // old images; the hints keep them
            for (const u64 handle : n.list) {
                inited.insert(handle);
                init_met[handle & (TableSize - 1)].store(handle, std::memory_order_relaxed);
            }
            break;
        case S5InitUse:
            if (!inited.contains(n.a)) init_early.fetch_add(1, std::memory_order_relaxed);
            break;
        case S5WbDeferred: {
            Advance(n.frame);
            const auto [it, fresh] = deferred.try_emplace({n.a, n.b});
            if (!fresh) { // only the last drawn goes back
                (it->second.owner != n.owner ? wb_dedup : wb_replaced).fetch_add(1, std::memory_order_relaxed);
            }
            it->second = {n.id, n.key, n.frame, n.owner};
            break;
        }
        case S5WbPulled: {
            Advance(n.frame);
            const auto it = std::ranges::find_if(deferred, [&](const auto& d) { return d.second.id == n.id; });
            if (it != deferred.end() && it->second.frame == n.frame && (n.key == 0 || it->second.key <= n.key)) {
                wb_pulled.fetch_add(1, std::memory_order_relaxed);
                deferred.erase(it);
            } else { // the book has no such picture drawn before this writer
                wb_differs.fetch_add(1, std::memory_order_relaxed);
            }
            break;
        }
        case S5WbCopied:
            Advance(n.frame);
            if (follow) follow->s5_wb_ran[n.owner].fetch_add(n.list.size(), std::memory_order_release);
            for (const u64 id : n.list) {
                if (std::ranges::any_of(deferred, [&](const auto& d) { return d.second.id == id; })) {
                    wb_copied_deferred.fetch_add(1, std::memory_order_relaxed);
                }
            }
            break;
        default:
            break;
        }
        ct_ns.fetch_add(u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now() - from)
                                .count()),
                        std::memory_order_relaxed);
    }

    /// FEAT-SGT-079 (S6, command thread): the inits it just recorded at a recorder's point
    /// (`real`), and those the recorder would have recorded there (`would`), as (handle, number).
    void S6Run(const std::vector<std::pair<u64, u64>>& real, const std::vector<std::pair<u64, u64>>& would) {
        s6_run.fetch_add(1, std::memory_order_relaxed);
        if (real.empty()) s6_empty.fetch_add(1, std::memory_order_relaxed);
        s6_inits.fetch_add(real.size(), std::memory_order_relaxed);
        if (inited.size() > (u64{1} << 20)) inited.clear(); // old images; the hints keep them
        if (s6_numbers.size() > (u64{1} << 20)) s6_numbers.clear();
        const auto has = [](const std::vector<std::pair<u64, u64>>& v, u64 number) {
            return std::ranges::any_of(v, [&](const auto& e) { return e.second == number; });
        };
        for (const auto& [handle, number] : real) {
            inited.insert(handle);
            init_met[handle & (TableSize - 1)].store(handle, std::memory_order_relaxed);
            if (number == 0) continue; // queued before the numbers began
            if (!s6_numbers.insert(number).second) s6_twice.fetch_add(1, std::memory_order_relaxed);
            if (has(would, number)) {
                s6_same.fetch_add(1, std::memory_order_relaxed);
            } else if (s6_would_first.erase(number)) {
                s6_later.fetch_add(1, std::memory_order_relaxed); // its recorder point ran first
            } else {
                s6_real_first.insert(number);
            }
        }
        for (const auto& [handle, number] : would) {
            if (number == 0 || has(real, number)) continue;
            if (s6_real_first.erase(number)) {
                s6_earlier.fetch_add(1, std::memory_order_relaxed);
            } else {
                s6_would_first.insert(number);
            }
        }
        S6Trim();
    }

    /// FEAT-SGT-079 (S7, command thread): a point of ticket `t` met in replay order. The first
    /// one settles it: uploaded here unless a later upload of the picture already ran.
    void S7Settle(Native::ImageRegistry& registry, u64 cmd, Native::UploadTicket& t, bool taker) {
        const auto from = std::chrono::steady_clock::now();
        s7_run.fetch_add(1, std::memory_order_relaxed);
        if (t.settled) {
            s7_after.fetch_add(1, std::memory_order_relaxed);
            if (taker) t.taker_ran = true;
            return;
        }
        if (!taker && t.taker_ran) s7_later.fetch_add(1, std::memory_order_relaxed);
        t.settled = true;
        if (taker) t.taker_ran = true;
        if (t.settles.fetch_add(1, std::memory_order_relaxed) != 0) s7_twice.fetch_add(1, std::memory_order_relaxed);
        if (s7_book.size() > (u64{1} << 20)) s7_book.clear(); // old pictures: their next ticket starts again
        S7Book& k = s7_book[t.id];
        bool upload = false;
        if (t.cancelled.load(std::memory_order_acquire) || t.gen <= k.gen) {
            s7_replaced.fetch_add(1, std::memory_order_relaxed);
            if (s8) { // FEAT-SGT-079 (S8): not due, newer bytes are there (or a recorder's upload)
                s8_gone.fetch_add(1, std::memory_order_relaxed);
                if (t.old_due) s8_gone_old_due.fetch_add(1, std::memory_order_relaxed);
                S8Discard(t);
            }
        } else if (s8 && t.hash != 0 && t.hash == k.hash && t.epoch == k.epoch) {
            // FEAT-SGT-079 (S8): not due, the picture holds these bytes from its last upload here.
            k.gen = t.gen;
            s8_same.fetch_add(1, std::memory_order_relaxed);
            if (t.old_due) s8_same_old_due.fetch_add(1, std::memory_order_relaxed);
            S8Discard(t);
        } else if (s8 && !t.staging) {
            // FEAT-SGT-079 (S8): due, but a hash only: the next use marks the picture stale again.
            // Counted for its next use (S8Restale), or its end (~ImageEntry): whoever clears the mark
            // takes the count back. This does, for a picture that is gone already.
            if (!t.back->s8_restale.exchange(true, std::memory_order_acq_rel)) {
                auto& waiting = Native::ImageRegistry::s8_waiting;
                waiting.fetch_add(1, std::memory_order_acq_rel);
                if (t.back.use_count() == 1 && t.back->s8_restale.exchange(false, std::memory_order_acq_rel)) {
                    waiting.fetch_sub(1, std::memory_order_acq_rel);
                }
            }
            s8_back.fetch_add(1, std::memory_order_relaxed);
            s8_due_old_not.fetch_add(1, std::memory_order_relaxed);
        } else {
            upload = true;
            k.gen = t.gen;
            if (s8) { // FEAT-SGT-079 (S8): due, recorded
                k.hash = t.hash;
                k.epoch = t.epoch;
                s8_due.fetch_add(1, std::memory_order_relaxed);
                if (!t.old_due) s8_due_old_not.fetch_add(1, std::memory_order_relaxed);
            }
        }
        s7_settled_all.fetch_add(1, std::memory_order_relaxed);
        if (t.given_up.load(std::memory_order_acquire)) { // FEAT-SGT-079 (free25c)
            s7_given_up.fetch_add(1, std::memory_order_relaxed);
            if (upload) s7_into_held.fetch_add(1, std::memory_order_relaxed); // into the held image: alive
        }
        if (upload) {
            if (LostBook::CommandsOn()) { // FEAT-SGT-079 (free25c): the copy's record
                LostBook::t_copy_from = {.from = taker ? 1u : 2u, .img_w = t.width, .img_h = t.height,
                                         .img_d = t.depth, .img_mips = t.mips, .img_layers = t.layers,
                                         .img_format = t.format, .given_up = t.given_up.load() ? 1u : 0u,
                                         .untiled = t.untile ? 1u : 0u, .made_job = t.made_job,
                                         .src_size = t.staging_size,
                                         .ticket_job = t.key, .ticket_gen = t.gen};
            }
            const bool recorded = registry.RecordTicket(cmd, t); // free25e: false: refused (counted there)
            LostBook::t_copy_from = {};
            if (recorded) {
                s7_uploaded.fetch_add(1, std::memory_order_relaxed);
                s7_uploaded_bytes.fetch_add(t.size, std::memory_order_relaxed);
            }
        } else {
            s7_unused_bytes.fetch_add(t.size, std::memory_order_relaxed);
        }
        (taker ? s7_same : s7_earlier).fetch_add(1, std::memory_order_relaxed);
        t.met.store(true, std::memory_order_release);
        Native::ImageRegistry::s7_open_tickets.fetch_sub(1, std::memory_order_acq_rel);
        // FEAT-SGT-079 (free25c): its buffers go now, from the sequencer (the device frees them once the
        // GPU ran what it recorded here and before); later points do nothing.
        t.owned_staging.reset();
        t.owned_scratch.reset();
        const u64 spent = u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now() - from).count());
        s7_ct_ns.fetch_add(spent, std::memory_order_relaxed);
        if (s8) s8_ns.fetch_add(spent, std::memory_order_relaxed); // FEAT-SGT-079 (S8)
        if (t.s5_serial != 0) { // S5's books: the picture holds this upload's content from here
            S5Note note{.kind = S5UploadDone, .id = t.id, .a = t.s5_serial, .key = t.key};
            Run(note);
        }
    }

    /// FEAT-SGT-079 (S7, command thread): a recorder recorded an upload of the picture itself.
    void S7Recorded(u64 id, u64 gen) {
        s7_run.fetch_add(1, std::memory_order_relaxed);
        if (s7_book.size() > (u64{1} << 20)) s7_book.clear();
        S7Book& k = s7_book[id];
        k.gen = std::max(k.gen, gen);
        k.hash = 0; // FEAT-SGT-079 (S8): what it uploaded is not in the book
    }

    void S6Trim() {
        for (auto* side : {&s6_real_first, &s6_would_first}) {
            if (side->size() > TableSize) { // images given up before both sides met them
                s6_unmatched.fetch_add(side->size(), std::memory_order_relaxed);
                side->clear();
            }
        }
    }
};

namespace {
std::atomic<bool> g_s5_live{false};                  // FEAT-SGT-079 (S5)
thread_local std::vector<Native::ImageEntry*> t_s5_uploaded; // filled inside RecordUploads
} // namespace

void NativeRenderer::InstallS5() {
    if (s5_books.load(std::memory_order_acquire)) {
        return; // the owners' rings may come later: a marker without one is counted
    }
    auto* const books = new S5Books{}; // never freed: markers may still be replayed at teardown
    books->follow = &merge_follow;
    merge_follow.s5_on = true;
    if (S6()) device->KeepInitShadow(); // FEAT-SGT-079 (S6): before the books go live

    g_s5_live.store(true, std::memory_order_relaxed);
    s5_books.store(books, std::memory_order_release);
    if (S7()) InstallS7(); // FEAT-SGT-079 (S7): its hooks read the books
    LOG_WARNING(Render_Vulkan, "FEAT-SGT-079: S5: uploads, image inits and write-backs are noted by markers "
                               "in each owner's ring; the command thread keeps their books in GPU order "
                               "and checks them (the recorders still record them where they did)");
    if (S6()) {
        LOG_WARNING(Render_Vulkan, "FEAT-SGT-079: S6: image inits are recorded by the command thread as it "
                                   "replays each list, where the recorder would have recorded them");
    }
}

u64 NativeRenderer::S5Id(const Native::ImageEntry* entry) {
    static std::atomic<u64> next{1};
    auto& slot = const_cast<std::atomic<u64>&>(entry->s5_id);
    u64 id = slot.load(std::memory_order_relaxed);
    if (id == 0) {
        const u64 fresh = next.fetch_add(1, std::memory_order_relaxed);
        id = slot.compare_exchange_strong(id, fresh, std::memory_order_relaxed) ? fresh : id;
    }
    return id;
}

u64 NativeRenderer::S5Job() {
    return AmdGpu::DrawPipe::JobItem() ? 0 : AmdGpu::DrawPipe::JobNumber();
}

void NativeRenderer::S5NoteUploaded(Native::ImageEntry& entry) {
    if (g_s5_live.load(std::memory_order_relaxed)) t_s5_uploaded.push_back(&entry);
}

CommandRing* NativeRenderer::S5Ring(Stream& s) {
    S5Books* const books = s5_books.load(std::memory_order_acquire);
    if (!books) {
        return nullptr;
    }
    CommandRing* const ring = s.cmd.Ring();
    if (!s.list) {
        books->no_list.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    if (!IsOwnRing(ring)) {
        books->no_ring.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    return ring;
}

void NativeRenderer::S5Mark(Stream& s, S5Note&& note) {
    CommandRing* const ring = S5Ring(s);
    if (!ring) {
        return;
    }
    S5Books* const books = s5_books.load(std::memory_order_relaxed);
    note.owner = RingOwner(ring); // FEAT-SGT-079 (free52): by index (b_ring 1, as before)
    const u32 owner = note.owner;
    const bool copies = note.kind == S5WbCopied;
    const u64 copied = note.list.size();
    books->written[note.kind].fetch_add(1, std::memory_order_relaxed);
    const u64 before = ring->Recorded();
    ring->RecordMarker([books, n = std::move(note)](Scheduler&) { books->Run(n); });
    // PERF-SGT-447: a marker is no command; a full barrier right before it is still the last.
    if (s.full_barrier_ring == ring && s.full_barrier_mark == before) {
        s.full_barrier_mark = ring->Recorded();
    }
    if (copies) merge_follow.s5_wb_written[owner].fetch_add(copied, std::memory_order_release);
}

void NativeRenderer::S5Uploaded(Stream& s) {
    std::vector<Native::ImageEntry*> made;
    made.swap(t_s5_uploaded);
    if (made.empty() || !S5Ring(s)) {
        return; // no marker: the upload count is left alone, so no user waits for one
    }
    const u64 key = S5Job();
    for (Native::ImageEntry* entry : made) {
        const u64 serial = entry->s5_uploads.fetch_add(1, std::memory_order_relaxed) + 1;
        S5Mark(s, {.kind = S5UploadDone, .id = S5Id(entry), .a = serial, .key = key});
    }
}

void NativeRenderer::S5Inited(Stream& s, std::vector<u64>& inited) {
    if (inited.empty() || !S5Ring(s)) {
        return;
    }
    S5Books* const books = s5_books.load(std::memory_order_relaxed);
    for (const u64 handle : inited) {
        books->init_noted[handle & (S5Books::TableSize - 1)].store(handle, std::memory_order_relaxed);
    }
    S5Mark(s, {.kind = S5InitDone, .key = S5Job(), .list = std::move(inited)});
}

namespace {
std::shared_ptr<Native::UploadTicket> OpenTicket(Native::ImageEntry& entry); // FEAT-SGT-079 (free28)
} // namespace

bool NativeRenderer::S5UseMarksOn() {
    // The books' check "a user replayed before its upload (its image's init)": a look at every picture
    // of every draw, for two counts. SHADGT_RECORDER_B_USE_MARKS=1 turns it on.
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_USE_MARKS");
        return env && env[0] == '1';
    }();
    return on;
}

void NativeRenderer::S5Uses(Stream& s, std::span<const Native::ImageEntry* const> bound) {
    S5Books* const books = s5_books.load(std::memory_order_relaxed);
    if (!books || bound.empty() || !s.list) {
        return;
    }
    const bool marks = S5UseMarksOn();
    if (!marks && Native::ImageRegistry::s7_open_tickets.load(std::memory_order_acquire) == 0) {
        return;
    }
    constexpr u64 mask = S5Books::TableSize - 1;
    // FEAT-SGT-079 (free28): the upload counts are read first, then the open tickets looked for. A ticket the other
    // recorder took after this work's S7Collect (it waited for `mutex` there, or the ticket came between) moves the
    // count only after it is published (TakeTicket), so a count read here that is ahead of the books always finds
    // its ticket below: its point goes before this work (a later user's point; the settle runs there if this list
    // replays first) and before the use's marker. Before, such a user had no point and could replay ahead of the
    // copy: S5's "a user replayed before its upload" (free25c 2, 1; free25d 26, 0, 13, 1).
    std::array<u64, 32> serials{};
    for (std::size_t i = 0; i < bound.size() && i < serials.size(); ++i) {
        if (bound[i] && bound[i]->from_cpu) serials[i] = bound[i]->s5_uploads.load(std::memory_order_acquire);
    }
    if (S7() && s.cmd.Ring()) {
        std::vector<std::shared_ptr<Native::UploadTicket>> late;
        for (const Native::ImageEntry* entry : bound) {
            if (!entry || !entry->from_cpu) continue;
            auto ticket = OpenTicket(const_cast<Native::ImageEntry&>(*entry));
            if (!ticket || std::ranges::find(s.s7_pointed, ticket) != s.s7_pointed.end() ||
                std::ranges::find(late, ticket) != late.end()) {
                continue;
            }
            late.push_back(std::move(ticket));
        }
        if (!late.empty()) {
            EndRendering();
            for (auto& ticket : late) S7Point(s, std::move(ticket), false);
            books->s7_late.fetch_add(late.size(), std::memory_order_relaxed);
            s.pipelines.Invalidate(); // the command thread may bind the untiling pipeline here
            ForgetBindings(s);
        }
    }
    if (!marks) return;
    u64 key = ~u64{0};
    for (std::size_t i = 0; i < bound.size(); ++i) {
        const Native::ImageEntry* entry = bound[i];
        if (!entry) continue;
        if (entry->from_cpu) {
            const u64 serial = i < serials.size() ? serials[i] : entry->s5_uploads.load(std::memory_order_acquire);
            const u64 id = serial ? entry->s5_id.load(std::memory_order_relaxed) : 0;
            if (id != 0 && books->upload_met[id & mask].load(std::memory_order_relaxed) != (id << 24 | (serial & 0xffffff))) {
                if (key == ~u64{0}) key = S5Job();
                S5Mark(s, {.kind = S5UploadUse, .id = id, .a = serial, .key = key});
            }
        }
        if (entry->image && entry->made_frame + 2 >= frame) { // inits follow the make closely
            const u64 handle = entry->image->NativeHandle();
            if (books->init_noted[handle & mask].load(std::memory_order_relaxed) == handle &&
                books->init_met[handle & mask].load(std::memory_order_relaxed) != handle) {
                if (key == ~u64{0}) key = S5Job();
                S5Mark(s, {.kind = S5InitUse, .a = handle, .key = key});
            }
        }
    }
}

void NativeRenderer::ReportS5() {
    S5Books* const b = s5_books.load(std::memory_order_acquire);
    if (!b) {
        return;
    }
    Scheduler::MergeFollow& f = merge_follow;
    const auto take = [](std::atomic<u64>& v) { return v.exchange(0, std::memory_order_relaxed); };
    std::array<u64, S5Kinds> w{}, r{};
    for (u32 k = 1; k < S5Kinds; ++k) {
        w[k] = take(b->written[k]);
        r[k] = take(b->run[k]);
    }
    const u64 upload_differs = take(b->upload_differs), wb_differs = take(b->wb_differs);
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-079 downstream S5 in 10 s: markers written/run: uploads {}/{}, upload users {}/{}, "
                "image inits {}/{}, init users {}/{}, write-backs deferred {}/{}, pulled forward {}/{}, copied "
                "{}/{}; not noted: no list open {}, not an owner's ring {} | placed at a different position "
                "than today {} (uploads {}, write-backs {}; must be 0 in turn); uploads the book would skip as "
                "made already {}; write-backs deduplicated across recorders {} (by the same recorder {}), "
                "pulled forward {}, left for the frame end {}, copied while still deferred {}; markers with no "
                "job {}, frames going back {} | checks (must be 0): a user replayed before its upload {}, "
                "before its image init {}; submits with a work tick {} (of them fences and labels {}) with "
                "a write-back copy recorded before them and not met {} (fences and labels {}) | command "
                "thread on markers {} us",
                w[S5UploadDone], r[S5UploadDone], w[S5UploadUse], r[S5UploadUse], w[S5InitDone], r[S5InitDone],
                w[S5InitUse], r[S5InitUse], w[S5WbDeferred], r[S5WbDeferred], w[S5WbPulled], r[S5WbPulled],
                w[S5WbCopied], r[S5WbCopied], take(b->no_list), take(b->no_ring), upload_differs + wb_differs,
                upload_differs, wb_differs, take(b->upload_again), take(b->wb_dedup), take(b->wb_replaced),
                take(b->wb_pulled), take(b->wb_frame_end), take(b->wb_copied_deferred), take(b->no_job),
                take(b->frame_back), take(b->use_early), take(b->init_early), take(f.s5_cpu_submits[0]),
                take(f.s5_cpu_submits[1]), take(f.s5_cpu_early[0]), take(f.s5_cpu_early[1]), take(b->ct_ns) / 1000);
}

// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=6, S6): image inits recorded by the command thread.
// Where a recorder would record the inits queued (or finds some queued), it records a command
// instead; the command thread runs it as it replays the list, and records every init queued by
// then into that list at that point. A picture's user comes after its make (a recorder makes it
// before it binds it), so the first point the command thread replays after the make, in GPU
// order, comes before every user: the point in the user's own list at the latest (each list
// that may use a picture with an init queued has one, before its work). The command thread
// takes only init_mutex (a leaf lock), never the renderer's mutex.
bool NativeRenderer::InitsPending(const Stream& s) {
    if (DownstreamLevel() < 6 || !S6() || !s5_books.load(std::memory_order_relaxed)) {
        return device->PendingImageInit();
    }
    // Images made before this list's last point are inited there at the latest (the command
    // thread replays that point before this list's later commands).
    if (device->ImagesMade() == s.s6_made_seen) {
        return false;
    }
    return device->PendingImageInit() || device->InitShadowPending();
}

void NativeRenderer::RecordInits(Stream& s, u32 path, std::vector<u64>* s5_inited) {
    S5Books* const books = S6() ? s5_books.load(std::memory_order_acquire) : nullptr;
    if (!books) {
        device->RecordPendingImageInit(*s.list, s5_inited);
        return;
    }
    s.s6_made_seen = device->ImagesMade(); // before the shadow: an image made after is the next point's
    std::vector<std::pair<u64, u64>> would; // the shadow: what the recorder records here today
    device->TakeInitShadow(would);
    for (const auto& [handle, number] : would) {
        books->init_noted[handle & (S5Books::TableSize - 1)].store(handle, std::memory_order_relaxed);
    }
    books->s6_points.fetch_add(1, std::memory_order_relaxed);
    if (would.empty()) books->s6_extra.fetch_add(1, std::memory_order_relaxed);
    if (!s.cmd.Ring()) { // no command thread replays this list: recorded here, as before
        std::vector<u64> here;
        device->RecordPendingImageInit(*s.list, &here);
        books->s6_left[path].fetch_add(1, std::memory_order_relaxed);
        books->s6_left_inits[path].fetch_add(here.size(), std::memory_order_relaxed);
        if (s5_inited) *s5_inited = std::move(here);
        return;
    }
    Native::Rhi::Device* const dev = device.get();
    s.cmd.Run([books, dev, would = std::move(would)](vk::CommandBuffer cmd) {
        const auto from = std::chrono::steady_clock::now();
        std::vector<std::pair<u64, u64>> real;
        dev->RecordPendingImageInitNative(reinterpret_cast<u64>(static_cast<VkCommandBuffer>(cmd)), &real);
        books->S6Run(real, would);
        books->s6_ct_ns.fetch_add(u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now() - from)
                                          .count()),
                                  std::memory_order_relaxed);
    });
}

// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=7, S7): uploads of textures the CPU wrote, recorded
// by the command thread. The recorder still finds the upload due (as today) and reads guest
// memory at that use: into upload memory (a ticket), as today's CPU staging does, only for the
// textures that staging would take the same way (ImageRegistry::S7Reason); an imported texture
// was read by the GPU when it ran the upload instead. The command thread decides in GPU order
// where the upload goes and whether a later upload of the picture already replaced it: it
// records it at the first point of the ticket it replays, the recorder's own point (where it
// records the upload today) or an earlier one, a point a recorder leaves before every later use
// while the ticket is open. Books only it touches (S5Books::s7_book); it takes no lock.
namespace {
// QueueUploadForUse's textures' open tickets, for this thread's next PrepareImages (S7).
thread_local std::vector<std::shared_ptr<Native::UploadTicket>> t_s7_used;

std::shared_ptr<Native::UploadTicket> OpenTicket(Native::ImageEntry& entry) {
    if (!entry.s7_open.load(std::memory_order_acquire)) {
        return {};
    }
    std::scoped_lock lock{entry.sources_mutex};
    std::shared_ptr<Native::UploadTicket> ticket = entry.s7_ticket;
    if (ticket && ticket->met.load(std::memory_order_acquire)) {
        entry.s7_open.store(false, std::memory_order_release);
        ticket.reset();
    }
    return ticket;
}
} // namespace

void NativeRenderer::InstallS7() {
    Native::ImageRegistry::S7Hooks hooks;
    hooks.where = [this](const Native::ImageEntry& entry) -> u32 {
        Stream& s = Ctx().stream;
        if (!s.list || !s.cmd.Ring()) {
            return 7; // no command thread replays the list
        }
        const VAddr address = entry.info.guest_address;
        const u64 size = entry.info.guest_size;
        if (RegionOver(address, size) || GridUploadSource(address, size, frame)) {
            return 5; // its bytes are the GPU's, read in GPU order where the recorder records them
        }
        return 0;
    };
    hooks.point = [this](Native::ImageEntry& entry, std::shared_ptr<Native::UploadTicket> ticket) {
        ticket->id = S5Id(&entry);
        ticket->key = S5Job();
        if (ticket->s5_serial != 0) { // S5's books: the command thread notes it when it settles it
            s5_books.load(std::memory_order_relaxed)->written[S5UploadDone].fetch_add(1, std::memory_order_relaxed);
        }
        S7Point(Ctx().stream, std::move(ticket), true);
    };
    hooks.recorded = [this](Native::ImageEntry& entry) {
        if (entry.s7_gen.load(std::memory_order_relaxed) == 0) {
            return; // never had a ticket
        }
        S5Books* const books = s5_books.load(std::memory_order_acquire);
        const u64 gen = entry.s7_gen.fetch_add(1, std::memory_order_relaxed) + 1;
        Stream& s = Ctx().stream;
        if (s.cmd.Ring()) {
            books->s7_marks.fetch_add(1, std::memory_order_relaxed);
            s.cmd.Run([books, id = S5Id(&entry), gen](vk::CommandBuffer) { books->S7Recorded(id, gen); });
            return;
        }
        // No point can go: an open ticket is dropped (its bytes are older than these).
        std::scoped_lock lock{entry.sources_mutex};
        if (entry.s7_ticket && !entry.s7_ticket->met.load(std::memory_order_acquire)) {
            entry.s7_ticket->cancelled.store(true, std::memory_order_release);
            books->s7_cancelled.fetch_add(1, std::memory_order_relaxed);
        }
    };
    hooks.use = [this, s8 = S8()](Native::ImageEntry& entry) {
        if (s8) [[unlikely]] registry->S8Check(entry); // FEAT-SGT-079 (S8): the way back first
        if (auto ticket = OpenTicket(entry)) t_s7_used.push_back(std::move(ticket));
    };
    hooks.decide = S8(); // FEAT-SGT-079 (S8)
    s5_books.load(std::memory_order_acquire)->s8 = hooks.decide;
    registry->SetS7Hooks(std::move(hooks));
    LOG_WARNING(Render_Vulkan, "FEAT-SGT-079: S7: uploads of textures the CPU wrote are decided and recorded "
                               "by the command thread (the recorder copies their bytes where it reads them today)");
    if (S8()) {
        LOG_WARNING(Render_Vulkan, "FEAT-SGT-079: S8: whether such an upload is due is decided by the sequencer "
                                   "(the command thread) in job order from its own book; the recorder hands "
                                   "candidates (bytes, or a hash only), and keeps the once-a-frame rule for "
                                   "textures of 4 MiB or more");
    }
}

// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=8, S8): the "is it due" decision of those uploads
// moves to the sequencer. A recorder, at a use whose texture was written since the last
// snapshot (needs_upload: set by the page watch, cleared by the recorder that reads the bytes
// into a candidate), hashes the bytes and copies them (old rule: due) or hands the hash alone
// (old rule: not due), or joins the open ticket of the same bytes. The sequencer, at the first
// point it replays, decides from its book (S7Book: the hash and epoch of the last upload it
// recorded, its upload numbers): older bytes than those there are dropped, the same bytes are
// not due, others are recorded; a hash-only candidate found due is handed back (s8_restale) and
// the picture's next use marks it stale with its hash forgotten. Kept on the recorder: the page
// watch and the once-a-frame rule of textures of 4 MiB or more (ImageRegistry::UploadDue).
void NativeRenderer::S8Uses(std::span<const Native::ImageEntry* const> bound) {
    S5Books* const books = s5_books.load(std::memory_order_acquire);
    if (!books) {
        return;
    }
    u64 skipped = 0;
    for (const Native::ImageEntry* entry : bound) {
        if (!entry || !entry->from_cpu) continue;
        auto& e = const_cast<Native::ImageEntry&>(*entry);
        registry->S8Check(e);
        if (e.s7_gen.load(std::memory_order_relaxed) != 0 && !e.needs_upload.load(std::memory_order_relaxed)) {
            ++skipped; // a texture that had a candidate, not written since its last one
        }
    }
    if (skipped) books->s8_skipped.fetch_add(skipped, std::memory_order_relaxed);
}

void NativeRenderer::ReportS8() {
    S5Books* const b = s5_books.load(std::memory_order_acquire);
    if (!b) {
        return;
    }
    const auto take = [](std::atomic<u64>& v) { return v.exchange(0, std::memory_order_relaxed); };
    const u64 full = registry->s7_tickets.load(std::memory_order_relaxed); // S7's line takes it
    const u64 hash_only = take(registry->s8_hash_only);
    const u64 due = take(b->s8_due), back = take(b->s8_back), same = take(b->s8_same), gone = take(b->s8_gone);
    const u64 same_old = take(b->s8_same_old_due), gone_old = take(b->s8_gone_old_due);
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-079 downstream S8 in 10 s: uses the recorder skipped (no write since a candidate's "
                "bytes were read) {}; candidates handed to the sequencer {} (with bytes {}, hash only {}), uses "
                "that joined an open ticket of the same bytes {}; decided by the sequencer: due {} (recorded {}, "
                "hash only so handed back stale {}), not due {} (same bytes as its last upload {}, replaced or "
                "cancelled {}); against the recorder's old rule: due where it said not {}, not due where it said "
                "due {} (same bytes {}, replaced or cancelled {}); discarded: hashes {}, snapshots {} ({} KiB); "
                "pictures marked stale again at a use {} | kept on the recorder: once-a-frame textures of 4 MiB "
                "or more {} | checks (must be 0 in turn): handed back stale {}, a user replayed before its upload "
                "{} | recorder on hash-only candidates {} us, sequencer settling (all of it, as S7's) {} us",
                take(b->s8_skipped), full + hash_only, full, hash_only, take(registry->s8_joined), due + back, due,
                back, same + gone, same, gone, take(b->s8_due_old_not),
                same_old + gone_old, same_old, gone_old, take(b->s8_discards), take(b->s8_discard_snaps),
                take(b->s8_discard_bytes) >> 10, take(registry->s8_restaled), take(registry->s8_large), back,
                b->use_early.load(std::memory_order_relaxed), take(registry->s8_added_ns) / 1000,
                take(b->s8_ns) / 1000);
}

void NativeRenderer::S7Collect(Stream& s, std::span<const Native::ImageEntry* const> bound,
                               std::vector<std::shared_ptr<Native::UploadTicket>>& out) {
    const auto consider = [&](std::shared_ptr<Native::UploadTicket> ticket) {
        if (!ticket || ticket->met.load(std::memory_order_acquire) ||
            std::ranges::find(s.s7_pointed, ticket) != s.s7_pointed.end() ||
            std::ranges::find(out, ticket) != out.end()) {
            return;
        }
        out.push_back(std::move(ticket));
    };
    for (const Native::ImageEntry* entry : bound) {
        if (entry) consider(OpenTicket(const_cast<Native::ImageEntry&>(*entry)));
    }
    for (auto& ticket : t_s7_used) {
        consider(std::move(ticket));
    }
    t_s7_used.clear();
}

void NativeRenderer::S7Point(Stream& s, std::shared_ptr<Native::UploadTicket> ticket, bool taker) {
    S5Books* const books = s5_books.load(std::memory_order_acquire);
    s.s7_pointed.push_back(ticket);
    books->s7_points[taker ? 0 : 1].fetch_add(1, std::memory_order_relaxed);
    s.cmd.Run([books, registry = registry.get(), ticket = std::move(ticket), taker](vk::CommandBuffer cmd) {
        books->S7Settle(*registry, reinterpret_cast<u64>(static_cast<VkCommandBuffer>(cmd)), *ticket, taker);
    });
}

void NativeRenderer::S7Uses(Stream& s, std::span<const Native::ImageEntry* const> bound) {
    if (Native::ImageRegistry::s7_open_tickets.load(std::memory_order_acquire) == 0) bound = {};
    std::vector<std::shared_ptr<Native::UploadTicket>> open;
    S7Collect(s, bound, open);
    if (open.empty() || !s.list || !s.cmd.Ring()) {
        return;
    }
    EndRendering();
    for (auto& ticket : open) {
        S7Point(s, std::move(ticket), false);
    }
    s.pipelines.Invalidate(); // the command thread may bind the untiling pipeline here
    ForgetBindings(s);
}

void NativeRenderer::ReportS7() {
    S5Books* const b = s5_books.load(std::memory_order_acquire);
    if (!b) {
        return;
    }
    const auto take = [](std::atomic<u64>& v) { return v.exchange(0, std::memory_order_relaxed); };
    auto& left = registry->s7_left;
    const u64 made = registry->s7_tickets_all.load(std::memory_order_relaxed);
    const u64 settled = b->s7_settled_all.load(std::memory_order_relaxed);
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-079 downstream S7 in 10 s: tickets (bytes a recorder copied at the use that "
                "found the texture stale) {} ({} KiB, recorder {} us); unchanged (hash as the last upload, "
                "nothing recorded, as today) {}; points at the ticket {}, at later users {}, run {}; "
                "settled by the command thread: uploaded {} ({} KiB), replaced by a later upload {} ({} "
                "KiB not uploaded); at the ticket's own point {}, at an earlier-replayed user's {}, after "
                "it (must be 0) {}; points after the settle {}; open now {} | uploads still recorded by a "
                "recorder: GPU-written or made of targets {}, sanitized or diagnosis {}, large or "
                "multi-sample {}, layered hashes {}, GPU region or grid {}, no snapshot memory or push "
                "bindings {}, list not replayed by the command thread {}, not wholly CPU-readable {}; "
                "noted for the books {}, tickets they cancelled {} | checks (must be 0): a user replayed "
                "before its upload {}, settled twice {} | command thread on uploads {} us | free25c: images an open "
                "ticket held (its entry gave the image up) {} since the start, tickets settled with their image "
                "held {} (uploaded into the held image {}; it stays alive until the ticket goes) | free25e (must be 0): "
                "S7 copies refused, regions outside the image {}; pooled images not of their pool's shape (dropped) {}; "
                "free28 (not an error): points for tickets taken after the work looked (left before its use markers) {}; "
                "stale pool books found under a new image's handle {} | images made for a texture another thread had "
                "made: back to the pool {}, books forgotten {}; views kept without their image {} (not errors)",
                take(registry->s7_tickets), take(registry->s7_ticket_bytes) >> 10,
                take(registry->s7_snapshot_ns) / 1000, take(registry->s7_unchanged), take(b->s7_points[0]),
                take(b->s7_points[1]), take(b->s7_run), take(b->s7_uploaded), take(b->s7_uploaded_bytes) >> 10,
                take(b->s7_replaced), take(b->s7_unused_bytes) >> 10, take(b->s7_same), take(b->s7_earlier),
                take(b->s7_later), take(b->s7_after), made > settled ? made - settled : 0, take(left[1]),
                take(left[2]), take(left[3]), take(left[4]), take(left[5]), take(left[6]), take(left[7]),
                take(left[8]), take(b->s7_marks), take(b->s7_cancelled), b->use_early.load(std::memory_order_relaxed),
                take(b->s7_twice), take(b->s7_ct_ns) / 1000,
                Native::g_s7_held.load(std::memory_order_relaxed), take(b->s7_given_up), take(b->s7_into_held),
                registry->s7_refused.load(std::memory_order_relaxed),
                recycle_wrong_shape.load(std::memory_order_relaxed), take(b->s7_late), recycle_stale_keys.load(std::memory_order_relaxed),
                take(recycle_returned), take(recycle_forgotten), RecycleQuarantined());
}

void NativeRenderer::ReportS6() {
    S5Books* const b = s5_books.load(std::memory_order_acquire);
    if (!b) {
        return;
    }
    const auto take = [](std::atomic<u64>& v) { return v.exchange(0, std::memory_order_relaxed); };
    const auto [dropped, never] = device->TakeInitDropCounts();
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-079 downstream S6 in 10 s: init points recorders left {} (of them where today's "
                "recorder records none {}), run by the command thread {} (finding nothing queued {}); inits "
                "the command thread recorded {}; against where the recorder would have put them: the same "
                "point {}, an earlier one {} (another list's point replayed first), a later one {} (must be "
                "0), given up unmatched {} | inits still recorded by a recorder (a list no command thread "
                "replays): pictures {} points ({} inits), depth stand-in {} ({}), resolve scratch {} ({}) "
                "| checks (must be 0): a user replayed before its init {}, an init recorded twice {}, an "
                "init due and never recorded {} | images given up with their init still queued {} | "
                "command thread on inits {} us",
                take(b->s6_points), take(b->s6_extra), take(b->s6_run), take(b->s6_empty), take(b->s6_inits),
                take(b->s6_same), take(b->s6_earlier), take(b->s6_later), take(b->s6_unmatched),
                take(b->s6_left[S6Images]), take(b->s6_left_inits[S6Images]), take(b->s6_left[S6DepthStandIn]),
                take(b->s6_left_inits[S6DepthStandIn]), take(b->s6_left[S6ResolveScratch]),
                take(b->s6_left_inits[S6ResolveScratch]), b->init_early.load(std::memory_order_relaxed),
                take(b->s6_twice), never, dropped, take(b->s6_ct_ns) / 1000);
}

u32 NativeRenderer::FeedGpuMin() {
    static const u32 feed_min = [] {
        const char* on = std::getenv("SHADGT_FEED_GPU");
        if (on && on[0] == '0') {
            return 0u;
        }
        const char* env = std::getenv("SHADGT_FEED_GPU_MIN");
        if (!env || !*env) return 128u;
        char* end = nullptr;
        const auto value = std::strtoull(env, &end, 10);
        if (*env == '-' || end == env || *end || value > UINT32_MAX) return 128u;
        return std::max<u32>(u32(value), 1u);
    }();
    return feed_min;
}

void NativeRenderer::ChunkFlushCheck() {
    // Long lists are run and submitted as they grow, so the GPU starts on them (as the old
    // path's SubmitChunkIfNeeded does).
    if (Ctx().stream.commands >= SpliceAfter) {
        Native::LockTime::FreeTakeAt(Native::LockTime::PointSplice); // FEAT-SGT-079 (free21): `mutex`'s
        if (r.liverpool->SecondQueueOn() && SecondOwnerHere()) {
            // FEAT-SGT-079: the second owner does not submit: its list goes with the next
            // submit, and the first owner's next hand-over feeds the GPU (`unfed`).
            if (Downstream()) { // FEAT-SGT-079: its own count of the commands it spliced
                downstream_books.spliced[ContextIndex()].fetch_add(Ctx().stream.commands, std::memory_order_release);
            } else {
                b_deal.unfed += u32(Ctx().stream.commands);
            }
            Splice();
            second_flushes_left.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (CommandThreadFeeds()) {
            FeedPointAfterSplice(true); // FEAT-SGT-079 (S4)
            return;
        }
        Splice();
        GateNote(GateSite::Submit); // FEAT-SGT-079
        r.scheduler.Flush();
        return;
    }
    // PERF-SGT-450: an idle GPU is fed lists of 128 commands or more, not 32. Each feed ends the
    // list and submits it, and the next list begins with a full barrier: in GT7's cockpit view
    // (~3,000 draws a frame, the recorder the bottleneck) ~80 a frame, now ~15 (~70 fewer list
    // starts and full barriers a frame). Tokyo replay, RTX 4070 laptop, in-run A/B over 4 min:
    // frame time -0.6 +- 0.6 ms, GPU busy -0.9 +- 0.4 ms. SHADGT_FEED_GPU_MIN=32: as before.
    const u32 feed_min = FeedGpuMin();
    if (feed_min == 0 || Ctx().stream.commands < feed_min || (Ctx().stream.commands & 15) != 0) {
        return;
    }
    // PERF-GTS-397: not while a parallel pass is open. With parallel recording the GPU is
    // often idle, so this ran every 16 draws: each time the open pass was closed (they
    // averaged 19 draws of the 64 one holds), the recorder waited for the pass workers
    // (0.6 s in 10 s at Tokyo), ended its list, submitted and began a new one, without the
    // command ring: 12,000 to 23,000 lists and 31,000 passes in 10 s. The list is still run
    // at SpliceAfter commands, and here once the pass has ended.
    if (const auto* parallel = FindParallelRuntime(this); parallel && parallel->active) {
        return;
    }
    const u64 tick = r.scheduler.CurrentTick();
    // FEAT-SGT-079 (S4): feeds hand out no ticks, so "the last tick handed out is done" would
    // hold almost always: the GPU is idle when what the command thread submitted is done.
    const bool feeds_downstream = CommandThreadFeeds();
    if (feeds_downstream ? r.scheduler.SubmittedWorkDone() : tick > 1 && r.scheduler.IsFree(tick - 1)) {
        if (r.liverpool->SecondQueueOn() && SecondOwnerHere()) {
            // FEAT-SGT-079: left to the first owner's next hand-over, by the same rule.
            second_feeds_left.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        Native::LockTime::FreeTakeAt(Native::LockTime::PointSplice); // FEAT-SGT-079 (free21): `mutex`'s
        if (feeds_downstream) {
            FeedPointAfterSplice(false);
            return;
        }
        Splice();
        GateNote(GateSite::Submit); // FEAT-SGT-079
        r.scheduler.Flush();
    }
}

bool NativeRenderer::CommandThreadFeeds() {
    // FEAT-SGT-079 (S4): only the main ring's owner's thread asks (the second owner submits none).
    return merge_follow.ct_feeds && DownstreamLevel() >= 4 && ContextIndex() == Scheduler::MergeFollow::MainOwner;
}

void NativeRenderer::FeedPointAfterSplice(bool long_list) {
    // FEAT-SGT-079 (S4): the list ends here (its length or an idle GPU) and the command thread,
    // meeting this record after it, submits it if its own rule says so: no submit here. As at a
    // hand-over, the main ring's state is set again from here.
    Splice();
    PushRequest(Scheduler::MergeFollow::FeedPoint, {u64{64} | (u64(long_list) << 7), 0, 0});
    r.scheduler.GetDynamicState().Invalidate();
}

void NativeRenderer::TrimIdleChunks() {
    static const bool enabled = [] {
        const char* env = std::getenv("SHADGT_NATIVE_CHUNK_TRIM");
        return !(env && env[0] == '0');
    }();
    if (!enabled || frame % 150 != 0) return;
    std::vector<Chunk> dropped;
    {
        std::scoped_lock lock{chunk_mutex};
        try { TrimIdleUploadChunks(free_chunks, free_chunks_low, dropped); }
        catch (const std::bad_alloc&) { return; } // optional trim leaves the pool intact
    }
    // Release completed buffers outside the pool mutex.
}

// DIAG-171 (port of shadgt7's switch; diagnosis, SHADGT_NATIVE_NO_REUSE): 1 = descriptor pools
// are never used again, 2 = upload chunks neither, 3 = chunks reused 16 GPU ticks later than
// they could be. They pile up: to see whether reuse races the GPU. 0 or unset: off.
static char NativeNoReuse() {
    static const char mode = [] {
        const char* env = std::getenv("SHADGT_NATIVE_NO_REUSE");
        return env && env[0] >= '1' && env[0] <= '3' ? env[0] : '0';
    }();
    return mode;
}

// FIX-SGT-140 (RyGT #103): device memory ran out with every upload chunk held by work not yet
// done, and the texture cache's eviction had not freed enough. At most once a frame, wait for the
// work already submitted (nothing new is submitted here: the stream being recorded stays open),
// then free what it held: the images, views and buffers retired since. The frame's end then
// evicts harder (VRAM-PRESSURE-001). false: already done this frame.
bool NativeRenderer::RelieveDeviceMemory() {
    Native::Rhi::g_device_memory_pressure.store(true, std::memory_order_relaxed);
    if (oom_relief_frame.exchange(frame, std::memory_order_relaxed) == frame) {
        return false;
    }
    const u64 current = r.scheduler.CurrentTick();
    if (current > 1) {
        r.scheduler.Wait(current - 1); // the last submitted tick: no flush
    }
    device->Collect();
    return true;
}

NativeRenderer::Chunk NativeRenderer::TakeChunk(u64 size, bool may_fail) {
    Native::SlowCallTrace<6> trace{t_timed, "take-upload-chunk",
        {"mutex", "timeline-query", "trim-free", "reclaim-retired", "take-free", "create-buffer"}};
    trace.Next(0, 0, size);
    auto* semaphore = r.scheduler.GetWorkSemaphore();
    std::scoped_lock lock{chunk_mutex};
    trace.Next(1);
    const auto has_available = [&] {
        return std::ranges::any_of(free_chunks, [&](const Chunk& chunk) {
            return chunk.buffer->Size() >= size;
        });
    };
    if (!has_available() && !retiring_chunks.empty()) {
        semaphore->Refresh();
    }
    const u64 known = semaphore->KnownGpuTick();
    // Loading can briefly need hundreds of MiB of upload chunks. Keep a bounded
    // reserve once their GPU work finishes instead of retaining that peak forever.
    trace.Next(2);
    trace.Next(3);
    // DIAG-171 (port): =2 keeps retired chunks out of reuse, =3 reuses them 16 ticks late.
    if (const char no_reuse = NativeNoReuse(); no_reuse != '2') {
        const u64 margin = no_reuse == '3' ? u64{16} : u64{0};
        CacheCompletedUploadChunks(free_chunks, retiring_chunks,
                                   known > margin ? known - margin : u64{0});
    }
    free_chunks_low = std::min(free_chunks_low, free_chunks.size());
    trace.Next(4);
    auto fit = free_chunks.end();
    for (auto it = free_chunks.begin(); it != free_chunks.end(); ++it) {
        if (it->buffer->Size() >= size &&
            (fit == free_chunks.end() || it->buffer->Size() < fit->buffer->Size())) fit = it;
    }
    if (fit != free_chunks.end()) {
        Chunk chunk = std::move(*fit);
        free_chunks.erase(fit);
        free_chunks_low = std::min(free_chunks_low, free_chunks.size());
        return chunk;
    }
    // FIX-SGT-140: memory ran out already this frame (and the wait was spent): a caller that can
    // do without gets none, and what is left goes to those that can't.
    if (may_fail && oom_relief_frame.load(std::memory_order_relaxed) == frame) {
        return {};
    }
    Chunk chunk;
    trace.Next(5);
    // DIAG-SGT-276: a cold-compile run held 7.2 GB of upload chunks (renderer 16 GB of Vulkan
    // memory on an 8 GB GPU). Chunks come back only once the GPU passes the tick of the list
    // that used them; this says how many wait and how far the GPU is behind. Only on this path
    // (no free chunk fits), at most every 5 s, and only past 512 MB waiting.
    {
        u64 waiting = 0;
        for (const auto& retired : retiring_chunks) waiting += retired.buffer->Size();
        static std::atomic<s64> last_ns{0};
        const s64 now_ns = std::chrono::steady_clock::now().time_since_epoch().count();
        if (waiting >= (512ull << 20) && now_ns - last_ns.load(std::memory_order_relaxed) >= 5'000'000'000ll) {
            last_ns.store(now_ns, std::memory_order_relaxed);
            u64 free_bytes = 0;
            for (const auto& c : free_chunks) free_bytes += c.buffer->Size();
            const u64 oldest = retiring_chunks.empty() ? 0 : retiring_chunks.front().retire_tick;
            LOG_WARNING(Render_Vulkan,
                        "DIAG-SGT-276: upload chunks waiting for the GPU: {} ({} MB), oldest at tick {}; "
                        "GPU done to tick {}, recording tick {} ({} ticks behind); {} free ({} MB); "
                        "{} MB more asked",
                        retiring_chunks.size(), waiting >> 20, oldest, known,
                        r.scheduler.CurrentTick(), r.scheduler.CurrentTick() - known,
                        free_chunks.size(), free_bytes >> 20, size >> 20);
        }
    }
    const bool forced_failure = may_fail && DiagForcedOutOfMemory(); // FIX-SGT-140 (diagnosis)
    const auto create = [&](u64 capacity, bool recycle = true) {
        Chunk result;
        if (forced_failure) return result;
        result.buffer = device->CreateBuffer({
        .size = capacity,
        .usage = Native::Rhi::BufferUsageStorage | Native::Rhi::BufferUsageUniform |
                 Native::Rhi::BufferUsageIndex | Native::Rhi::BufferUsageVertex |
                 Native::Rhi::BufferUsageIndirect | Native::Rhi::BufferUsageTransferSrc,
        .memory = Native::Rhi::MemoryKind::Upload,
        .name = "native upload",
        // PERF-GTS-363: a chunk made for one large texture (a CPU-staged upload larger than
        // the standard chunk) took 100 to 145 ms to create, and the chunk cache's 128 MB
        // budget freed it again before the next large texture: a long frame each time.
        // Freed, its memory waits in the upload copy pool for the next one of its size.
        .recycle = recycle && capacity > ChunkSize(),
        });
        return result;
    };
    const u64 capacity = UploadChunkCapacity(size, ChunkSize());
    const auto usable = [](const Chunk& made) { return made.buffer && made.buffer->Mapped(); };
    chunk = create(capacity);
    const auto recover = [&] {
        device->DestroyCompletedBuffer(std::move(chunk.buffer)); // Never submitted.
        chunk = RecoverUploadMemory(
            size, r.scheduler.CurrentTick(), true, free_chunks, retiring_chunks,
            [&] { semaphore->Refresh(); return semaphore->KnownGpuTick(); },
            [&](u64 tick) { r.scheduler.Wait(tick); },
            [&](std::unique_ptr<Native::Rhi::Buffer> buffer) {
                device->DestroyCompletedBuffer(std::move(buffer));
            },
            [&] { device->Collect(); return create(capacity); });
        free_chunks_low = std::min(free_chunks_low, free_chunks.size());
    };
    if (!usable(chunk)) {
        LOG_WARNING(Render_Vulkan,
                    "FIX-276: reclaiming completed upload allocations for {} bytes", size);
        recover();
    }
    if (!usable(chunk)) {
        // FIX-SGT-140: the work already submitted frees what it holds once done; then a chunk
        // of just the size asked for (not the standard 4 MB, or the next power of two).
        const bool relieved = RelieveDeviceMemory();
        if (relieved) recover();
        if (!usable(chunk) && capacity > size) {
            device->DestroyCompletedBuffer(std::move(chunk.buffer)); // Never submitted.
            // Not recycled: its size class would round it up again.
            chunk = create(Common::AlignUp(size, u64{64} << 10), false);
        }
        static std::atomic<u32> logged{};
        if (OutOfMemoryLogDue(logged)) {
            LOG_WARNING(Render_Vulkan,
                        "FIX-SGT-140: upload memory ran out ({} bytes): {} after waiting for "
                        "the submitted work{}{}",
                        size, usable(chunk) ? "found" : "none", relieved ? "" : " (waited already this frame)",
                        usable(chunk) || !may_fail ? "" : "; this upload is skipped");
        }
    }
    if (!usable(chunk) && may_fail) {
        device->DestroyCompletedBuffer(std::move(chunk.buffer)); // Never submitted.
        return {};
    }
    ASSERT_MSG(usable(chunk), "NAT-100: no upload memory ({} bytes)", size);
    return chunk;
}

std::tuple<vk::Buffer, u64, u8*> NativeRenderer::Allocate(u64 size, u64 align, bool* backing_proven,
                                                          bool may_fail) {
    Stream& s = Ctx().stream;
    align = std::max<u64>(align, 16);
    if (s.chunks.empty() ||
        Common::AlignUp(s.chunk_used, align) + size > s.chunks.back().buffer->Size()) {
        // FIX-SGT-140: may_fail, a caller that can do without (it gets no memory) when device
        // memory has run out.
        Chunk chunk = TakeChunk(size, may_fail);
        if (!chunk.buffer) {
            if (backing_proven) *backing_proven = false;
            return {vk::Buffer{}, 0, nullptr};
        }
        s.chunks.push_back(std::move(chunk));
        s.chunk_used = 0;
    }
    const auto& buffer = *s.chunks.back().buffer;
    const u64 offset = Common::AlignUp(s.chunk_used, align);
    s.chunk_used = offset + size;
    const vk::Buffer handle{Handle<VkBuffer_T>(buffer.NativeHandle())};
    if(backing_proven) *backing_proven=bool(handle) && buffer.Mapped() && size &&
        offset<=buffer.Size() && size<=buffer.Size()-offset;
    return {handle, offset, buffer.Mapped() + offset};
}

vk::DescriptorBufferInfo NativeRenderer::UploadFlatData(u32 stage, const u8* source, u32 size, bool* backing_proven) {
    Native::SlowCallTrace<5> trace{t_timed, "upload-flat-data",
        {"compare", "allocate", "copy-upload", "copy-reference", "finish"}};
    trace.Next(0, reinterpret_cast<u64>(source), size);
    const bool reuse_enabled = FlatUploadReuseEnabled();
    auto& memo = UploadMemoFor(this);
    const std::span<const u8> bytes{source, size};
    FlatUploadMemo::Lookup lookup;
    if (reuse_enabled) {
        lookup = memo.Find(stage, bytes, [this](const void* data, size_t length) {
            NATIVE_DIAGNOSTIC(stats.flat_upload_bytes_hashed += length);
            return Native::Parallel::AdaptiveXXH3(data, length);
        });
        if (lookup.binding) {
            if(backing_proven)*backing_proven=lookup.backing_proven;
            NATIVE_DIAGNOSTIC(++stats.flat_upload_hits);
            NATIVE_DIAGNOSTIC(stats.flat_upload_bytes_saved += size);
            return *lookup.binding;
        }
    }
    // This is also the uploaded count in the existing report: include bypasses.
    NATIVE_DIAGNOSTIC(++stats.flat_upload_misses);
    trace.Next(1);
    bool allocated_backing=false;
    const auto [buffer, offset, data] = Allocate(size, r.instance.StorageMinAlignment(), backing_proven?&allocated_backing:nullptr);
    if(backing_proven)*backing_proven=allocated_backing;
    trace.Next(2);
    std::memcpy(data, source, size);
    NATIVE_DIAGNOSTIC(stats.flat_upload_bytes_uploaded += size);
    const vk::DescriptorBufferInfo binding{buffer, offset, size};
    trace.Next(3);
    if (reuse_enabled) {
        memo.Store(lookup, stage, bytes, binding, allocated_backing);
        if (lookup.slot < 128) NATIVE_DIAGNOSTIC(stats.flat_upload_reference_bytes += size);
    }
    trace.Next(4);
    return binding;
}

vk::DescriptorPool NativeRenderer::TakeDescriptorPool() {
    const vk::Device vk_device = r.instance.GetDevice();
    vk::DescriptorPool ready;
    bool reset = false;
    // DIAG-171 (port): SHADGT_NATIVE_NO_REUSE=1 or 2: a new pool each time (diagnosis).
    if (const char no_reuse = NativeNoReuse(); no_reuse != '1' && no_reuse != '2') {
        std::scoped_lock lock{chunk_mutex};
        std::tie(ready, reset) = Native::TakeReadyDescriptorPool(free_pools, retiring_pools,
            r.scheduler.GetWorkSemaphore()->KnownGpuTick());
    }
    if (ready) {
        if (reset) std::ignore = vk_device.resetDescriptorPool(ready);
        return ready;
    }
    static constexpr std::array<vk::DescriptorPoolSize, 5> sizes{{
        {vk::DescriptorType::eStorageBuffer, 8192},
        {vk::DescriptorType::eStorageBufferDynamic, 8192}, // PERF-GTS-374
        {vk::DescriptorType::eSampledImage, 8192},
        {vk::DescriptorType::eStorageImage, 1024},
        {vk::DescriptorType::eSampler, 4096},
    }};
    const auto [result, pool] = vk_device.createDescriptorPool(vk::DescriptorPoolCreateInfo{
        .maxSets = 512,
        .poolSizeCount = static_cast<u32>(sizes.size()),
        .pPoolSizes = sizes.data(),
    });
    ASSERT_MSG(result == vk::Result::eSuccess, "NAT-100: no descriptor pool");
    return pool;
}

bool NativeRenderer::HasImageBacking(VAddr address, u64 size) {
    // GPU-written regions are authoritative even without complete CPU backing.
    // Require containment, not just overlap; malformed spans still fail closed.
    constexpr VAddr MaxGpuAddress = 0x10000000000;
    if (!address || !size || address >= MaxGpuAddress || size > MaxGpuAddress - address) {
        return false;
    }
    bool view_answered = false; // FEAT-SGT-079 (S13)
    {
        std::shared_lock lock{buffer_map_mutex};
        if (region_readers) [[unlikely]] { // FEAT-SGT-079 (S13): the region holding `address`, from the view
            if (auto over = RegionsFrom(address, address + 1, false); over.from_view) {
                if (over.More() && address >= over->begin && size <= over->end - address) return true;
                view_answered = true;
            }
        }
        auto it = view_answered ? regions.begin() : regions.upper_bound(address);
        if (!view_answered && it != regions.begin()) {
            const auto& region = std::prev(it)->second;
            if (address >= region.begin && address < region.end &&
                size <= region.end - address) {
                return true;
            }
        }
    }
    return Core::RytyMemory::IsValidMapping(address, size);
}

// FIX-GT7-184: whether nothing can be read for a texture of this layout that has no image yet:
// no page of its guest range is committed (its copy would be zeros), the GPU wrote no region there
// (NAT-107 uploads from those) and drew no picture there (NAT-104 copies those in: the shadow maps
// at 0x2900000000 are textures over memory the CPU never maps, so never committed).
bool NativeRenderer::NothingToRead(const VideoCore::ImageInfo& info) {
    const VAddr begin = info.guest_address;
    const u64 size = info.guest_size;
    if (Native::AnyCommittedPage(begin, size) || RegionOver(begin, size)) {
        return false;
    }
    bool drawn = false;
    registry->ForEachOverlapping(begin, begin + size,
                                 [&](Native::ImageEntry& other) { drawn |= !other.from_cpu; });
    return !drawn;
}

// PERF-GT7-262 (SHADGT_FLUSH_REGION_CURRENT, off by default): a write-back flush marked every
// region page under the picture dirty, with its whole-page download, although the same flush
// copies the picture's bytes into the region in the same list. The next use took those pages
// and copied the same bytes in again, from guest memory, behind a barrier that ends the
// rendering. In GT7's paused Tokyo replay one 8 MB scratch region (0x1026020000) took 296 of the
// 317 MB copied into regions this way: about 3 takes a frame, all from flush marks, none from the
// CPU (SHADGT_RECORDER_B_CHURN=1 counts). Separate from PERF-GT7-205, which decides which
// pictures are written back at all (that region's 512 KB picture is over its 256 KB limit, and
// not writing it back would leave the region without these bytes).
// 1: a page wholly under the picture, whose bytes its region copy writes into that region's
// buffer, is not marked; the mark is held (flush_current_pages). A use that takes nothing there
// drops it; a take of the page (the CPU wrote it since) files the held download first, so it
// copies what it copies today; a merge files the mark on the new region; unmaps and remaps drop
// it. 2: on and off in turns, 10 s each (by the clock), each 10 s line saying which.
// With SHADGT_RECORDER_B_CHURN=1, some pages dropped at a use are checked: the region's page and
// guest memory's are copied side by side right there in the list, and compared once the GPU ran
// them (a mismatch the CPU did not mark since must not happen).
#ifdef _WIN32
extern "C" __declspec(dllimport) int __stdcall QueryThreadCycleTime(void*, unsigned long long*);
extern "C" __declspec(dllimport) void* __stdcall GetCurrentThread();
#endif
namespace {
struct FlushCurrentCounts {
    std::atomic<u64> held{}, marked{}, filed{}, dropped{}, merged{}, takes_avoided{},
        ends_avoided{}, compared{}, mismatches{}, cpu_mismatches{}, not_arrived{};
};
FlushCurrentCounts g_flush_current;
struct FlushCurrentProbe {
    std::unique_ptr<Native::Rhi::Buffer> buffer; ///< region page, guest page, the GPU's marker
    u64 tick, frame;
    VAddr page;
};
std::mutex g_flush_current_probe_mutex;
std::vector<FlushCurrentProbe> g_flush_current_probes;
constexpr u32 FlushCurrentMarker = 0x26202620u; ///< written by the GPU after the two copies
u64 FlushCurrentWindow(std::chrono::steady_clock::time_point at) {
    return u64(std::chrono::duration_cast<std::chrono::seconds>(at.time_since_epoch()).count() / 10);
}
#ifdef _WIN32
u64 FlushCurrentThreadCycles() {
    unsigned long long cycles{};
    QueryThreadCycleTime(GetCurrentThread(), &cycles);
    return cycles;
}
#else
u64 FlushCurrentThreadCycles() {
    return 0;
}
#endif
} // namespace

int NativeRenderer::FlushCurrentMode() {
    static const int mode = [] {
        const char* env = std::getenv("SHADGT_FLUSH_REGION_CURRENT");
        return env && (env[0] == '1' || env[0] == '2') && env[1] == '\0' ? env[0] - '0' : 0;
    }();
    return mode;
}

bool NativeRenderer::FlushCurrentArm() {
    const int mode = FlushCurrentMode();
    if (mode != 2) {
        return mode == 1;
    }
    // A pure function of the clock, so both recorders' flushes agree: even windows on.
    return FlushCurrentWindow(std::chrono::steady_clock::now()) % 2 == 0;
}

void NativeRenderer::FlushCurrentCount(u64 held, u64 marked) {
    g_flush_current.held.fetch_add(held, std::memory_order_relaxed);
    g_flush_current.marked.fetch_add(marked, std::memory_order_relaxed);
}

void NativeRenderer::FlushCurrentUse(Region& region, VAddr begin, VAddr end) {
    u64 dropped = 0;
    VAddr first = 0; // the page the check (CHURN=1) copies: in turns first, last, one between
    static std::atomic<u64> pick{};
    {
        std::scoped_lock lock{region_dirty_mutex};
        const auto from = flush_current_pages.lower_bound(Common::AlignDown(begin, 4096));
        const auto to = flush_current_pages.lower_bound(end);
        dropped = u64(std::distance(from, to));
        if (dropped != 0 && ChurnOn()) {
            const u64 turn = pick.fetch_add(1, std::memory_order_relaxed) % 3;
            const u64 index = turn == 0 ? 0 : turn == 1 ? dropped - 1 : dropped / 2;
            first = *std::next(from, std::ptrdiff_t(index));
        }
        flush_current_pages.erase(from, to);
        const auto left = flush_current_pages.lower_bound(region.begin);
        region.flush_current_any.Set(left != flush_current_pages.end() && *left < region.end);
    }
    if (dropped == 0) {
        return;
    }
    // The take a flush mark caused here today, and its barrier, which ends the rendering.
    g_flush_current.dropped.fetch_add(dropped, std::memory_order_relaxed);
    g_flush_current.takes_avoided.fetch_add(1, std::memory_order_relaxed);
    if (Ctx().stream.rendering) g_flush_current.ends_avoided.fetch_add(1, std::memory_order_relaxed);
    if (!ChurnOn()) [[likely]] {
        return;
    }
    // SHADGT_RECORDER_B_CHURN=1: one page dropped, at most 4 a frame and 64 waiting; none while
    // a bind queues its work (PERF-SGT-062). The check's barrier ends the rendering (the count
    // above is of the uses, not of this).
    if (Ctx().commit.queueing) {
        return;
    }
    static u64 probe_frame = ~u64{0};
    static u32 probes_this_frame = 0;
    std::scoped_lock probe_lock{g_flush_current_probe_mutex};
    if (probe_frame != frame) {
        probe_frame = frame;
        probes_this_frame = 0;
    }
    auto* direct = r.buffer_cache.GetDirectMemory();
    if (probes_this_frame >= 4 || g_flush_current_probes.size() >= 64 || !direct ||
        direct->ImportsRefused() || first < region.begin || first + 4096 > region.end ||
        !direct->EnsureImported(first, 4096)) {
        return;
    }
    auto parts = direct->PlanLeasedParts(first, 4096, 4, 4);
    if (!parts) {
        return;
    }
    auto buffer = device->CreateBuffer({.size = 8192 + 16,
                                        .usage = Native::Rhi::BufferUsageStorage |
                                                 Native::Rhi::BufferUsageTransferDst,
                                        .memory = Native::Rhi::MemoryKind::Readback,
                                        .name = "flush current check"});
    if (!buffer || !buffer->Mapped()) {
        return;
    }
    ++probes_this_frame;
    const vk::Buffer out{Handle<VkBuffer_T>(buffer->NativeHandle())};
    Stream& s = Begin();
    GlobalBarrier(); // what the list did before this use is done
    s.cmd.copyBuffer(vk::Buffer{Handle<VkBuffer_T>(region.buffer->NativeHandle())}, out,
                     vk::BufferCopy{.srcOffset = first - region.begin, .dstOffset = 0, .size = 4096});
    for (auto& part : *parts) {
        s.cmd.copyBuffer(part.buffer, out,
                         vk::BufferCopy{.srcOffset = part.view_offset,
                                        .dstOffset = 4096 + part.range_offset, .size = part.size});
        s.imported_view_leases.push_back(std::move(part.lease));
    }
    GlobalBarrier();
    s.cmd.fillBuffer(out, 8192, 16, FlushCurrentMarker); // an unrun list leaves no marker
    GlobalBarrier();
    g_flush_current_probes.push_back({std::move(buffer), r.scheduler.CurrentTick() + 1, frame, first});
}

void NativeRenderer::FlushCurrentFile(Region& region, VAddr begin, VAddr end,
                                      std::span<const VAddr> pages) {
    std::vector<std::array<VAddr, 3>> marks;
    u64 filed = 0, dropped = 0;
    {
        std::scoped_lock lock{region_dirty_mutex};
        auto it = flush_current_pages.lower_bound(Common::AlignDown(begin, 4096));
        if (it == flush_current_pages.end() || *it >= end) {
            return;
        }
        while (it != flush_current_pages.end() && *it < end) {
            const VAddr page = *it;
            if (std::ranges::binary_search(pages, page)) {
                // What the flush's mark would have left: the whole page downloaded.
                Native::AddPageDownloadRange(downloaded_ranges[page], page, page + 4096);
                if (map_count) marks.push_back({page, page, page + 4096});
                ++filed;
            } else {
                ++dropped; // not dirty: this take would have taken it, the region holds it
            }
            it = flush_current_pages.erase(it);
        }
        const auto left = flush_current_pages.lower_bound(region.begin);
        region.flush_current_any.Set(left != flush_current_pages.end() && *left < region.end);
    }
    g_flush_current.filed.fetch_add(filed, std::memory_order_relaxed);
    g_flush_current.dropped.fetch_add(dropped, std::memory_order_relaxed);
    if (!marks.empty()) MapDownloadsSet(std::move(marks)); // FEAT-SGT-079: before the take's reads
}

void NativeRenderer::FlushCurrentMerge(Region& region, std::vector<std::array<VAddr, 3>>& marks) {
    u64 merged = 0;
    {
        std::scoped_lock books{write_books_mutex}; // FEAT-SGT-079: before region_dirty_mutex
        std::scoped_lock lock{region_dirty_mutex};
        auto it = flush_current_pages.lower_bound(region.begin);
        while (it != flush_current_pages.end() && *it < region.end) {
            const VAddr page = *it;
            region.MarkDownloadPage(page, false);
            Native::AddPageDownloadRange(downloaded_ranges[page], page, page + 4096);
            if (map_count) marks.push_back({page, page, page + 4096});
            ++merged;
            it = flush_current_pages.erase(it);
        }
    }
    g_flush_current.merged.fetch_add(merged, std::memory_order_relaxed);
}

void NativeRenderer::FlushCurrentFrame() {
    if (FlushCurrentMode() == 0) [[likely]] {
        return;
    }
    // The arms' frames: a frame is counted for the arm it began and ended in, not the first one
    // after a change. Frame ms is between these calls; recorder cycles are this thread's.
    struct Arm {
        std::vector<double> ms;
        u64 cycles = 0;
    };
    static std::mutex mutex;
    static std::array<Arm, 2> arms;
    static std::chrono::steady_clock::time_point last{};
    static u64 last_cycles = 0, last_window = 0;
    static int last_arm = -1, settled = 0;
    std::scoped_lock lock{mutex};
    const auto now = std::chrono::steady_clock::now();
    const u64 cycles = FlushCurrentThreadCycles();
    const u64 window = FlushCurrentWindow(now);
    const int arm = FlushCurrentArm() ? 1 : 0;
    if (last_arm == arm && settled > 0) {
        arms[arm].ms.push_back(std::chrono::duration<double, std::milli>(now - last).count());
        arms[arm].cycles += cycles - last_cycles;
    }
    settled = last_arm == arm ? std::min(settled + 1, 2) : 0;
    last_arm = arm;
    last = now;
    last_cycles = cycles;
    // SHADGT_RECORDER_B_CHURN=1: the checks the GPU ran.
    if (ChurnOn()) {
        const u64 done = r.scheduler.GetWorkSemaphore()->KnownGpuTick();
        std::scoped_lock probe_lock{g_flush_current_probe_mutex};
        for (auto it = g_flush_current_probes.begin(); it != g_flush_current_probes.end();) {
            if (it->tick > done) {
                ++it;
                continue;
            }
            it->buffer->Invalidate();
            const u8* bytes = it->buffer->Mapped();
            u32 marker = 0;
            std::memcpy(&marker, bytes + 8192, 4);
            if (marker != FlushCurrentMarker) {
                if (frame - it->frame < 300) {
                    ++it;
                    continue;
                }
                g_flush_current.not_arrived.fetch_add(1, std::memory_order_relaxed);
                it = g_flush_current_probes.erase(it);
                continue;
            }
            g_flush_current.compared.fetch_add(1, std::memory_order_relaxed);
            if (std::memcmp(bytes, bytes + 4096, 4096) != 0) {
                // A CPU write since the use explains it (the guest copy ran later than the
                // record): the page is marked again, or was taken since.
                const VAddr page = it->page;
                bool cpu = false;
                {
                    std::scoped_lock books{write_books_mutex};
                    std::scoped_lock dirty_lock{region_dirty_mutex};
                    cpu = page_snapshots.contains(page) || ahead_pages.contains(page) ||
                          remapped_pages.contains(page) ||
                          std::ranges::any_of(pending_region_writes, [&](const auto& range) {
                              return range.first < page + 4096 && page < range.second;
                          });
                    if (Region* region = RegionOver(page, 1); region && !cpu) {
                        cpu = std::ranges::find(region->dirty_pages, page) != region->dirty_pages.end();
                        const auto at = region->cpu_pages->find(page);
                        cpu |= at != region->cpu_pages->end() && at->second >= it->frame;
                    }
                }
                auto& count = cpu ? g_flush_current.cpu_mismatches : g_flush_current.mismatches;
                if (count.fetch_add(1, std::memory_order_relaxed) < 8) {
                    u64 at = 0;
                    while (at < 4096 && bytes[at] == bytes[4096 + at]) ++at;
                    LOG_WARNING(Render_Vulkan,
                                "PERF-GT7-262: the region's page {:#x} differs from guest memory at "
                                "a use (frame {}), first at +{:#x}{}",
                                page, it->frame, at, cpu ? "; the CPU wrote it since" : "");
                }
            }
            it = g_flush_current_probes.erase(it);
        }
    }
    if (last_window == 0) last_window = window;
    if (window == last_window) {
        return;
    }
    // The window that ended: its arm (mode 2: even windows on), which its counts belong to.
    const bool ended_on = FlushCurrentMode() == 1 || last_window % 2 == 0;
    last_window = window;
    auto& c = g_flush_current;
    std::string text;
    for (int a = 1; a >= 0; --a) {
        auto& ms = arms[a].ms;
        if (ms.empty()) continue;
        double total = 0;
        for (const double v : ms) total += v;
        std::ranges::sort(ms);
        text += fmt::format("; arm {}: {} frames, ms a frame mean {:.3f} median {:.3f}, recorder "
                            "Mcycles a frame {:.2f}",
                            a ? "on" : "off", ms.size(), total / double(ms.size()),
                            ms[ms.size() / 2], double(arms[a].cycles) / 1e6 / double(ms.size()));
        ms.clear();
        arms[a].cycles = 0;
    }
    std::string check;
    if (ChurnOn()) {
        check = fmt::format("; check: compared {}, mismatches {} (must be 0), with a CPU write "
                            "since {}, not arrived {}",
                            c.compared.exchange(0), c.mismatches.exchange(0),
                            c.cpu_mismatches.exchange(0), c.not_arrived.exchange(0));
    }
    LOG_WARNING(Render_Vulkan,
                "PERF-GT7-262 (10 s, SHADGT_FLUSH_REGION_CURRENT={}, this window {}): flush pages "
                "held {}, marked {}; held marks filed at takes {}, dropped at uses {}, filed at "
                "merges {}; takes avoided {}, rendering ends avoided {}; pages held now {}{}{}",
                FlushCurrentMode(), ended_on ? "on" : "off", c.held.exchange(0), c.marked.exchange(0),
                c.filed.exchange(0), c.dropped.exchange(0), c.merged.exchange(0),
                c.takes_avoided.exchange(0), c.ends_avoided.exchange(0),
                [&] {
                    std::scoped_lock dirty_lock{region_dirty_mutex};
                    return flush_current_pages.size();
                }(),
                text, check);
}

} // namespace Vulkan
