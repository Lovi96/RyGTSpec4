// REFACTOR-SGT-308: NativeRenderer's image writebacks, upload chunks and descriptor pools, moved from vk_rasterizer_native.cpp.
#include "common/read_once.h"
#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"
#include "video_core/renderer_vulkan/card_writes.h"
#include "ryty_gpu/ryty_vr_in_place.h"
#include "ryty_gpu/ryty_vr_ab.h"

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
    // PERF-GT7-752: FIX-SGT-309 let tiled pictures of up to 512 KB go back, for an RGBA8 thumbnail of 360x203. GT7's
    // small light pictures (bloom, blurs, the reflection cube's levels) of 256 to 512 KB came with it, after every draw.
    static const bool light_goes_back = [] {
        const char* env = std::getenv("SHADGT_GT7_WRITEBACK_HDR");
        return env && env[0] == '1';
    }();
    const u64 kept_to = !light_goes_back && entry->info.pixel_format == vk::Format::eB10G11R11UfloatPack32
                            ? 512_KB : 256_KB;
    if (gt7_cpu_formats_only && entry->info.guest_size <= kept_to &&
        entry->info.guest_address < 0xe000000000ULL &&
        entry->info.pixel_format != vk::Format::eR16G16B16A16Sfloat &&
        entry->info.pixel_format != vk::Format::eR32Sfloat) {
        return false;
    }
    // PERF-GT7-889 (SHADGT_GT7_WRITEBACK_SPRAY=0: not written back; off, no gain at rainy SUGO: -1.0 % +-0.9): the larger tiled RGBA16F ones are steps of the exposure (246x16) and the spray; only their
    // 16x16 end is read by the CPU. A copy, a tiling job and their barriers each, up to two a picture in the rain.
    static const bool spray_goes_back = [] {
        const char* env = std::getenv("SHADGT_GT7_WRITEBACK_SPRAY");
        return !(env && env[0] == '0');
    }();
    if (gt7_cpu_formats_only && !spray_goes_back && entry->info.pixel_format == vk::Format::eR16G16B16A16Sfloat && entry->info.props.is_tiled &&
        entry->info.guest_size > 64_KB && entry->info.guest_size <= 512_KB && entry->info.guest_address < 0xe000000000ULL && RytyVr::Ab::Side('w')) {
        return false;
    }
    NoteGpuWrite(frame, entry->info.guest_address, entry->info.guest_size); // PERF-GT7-885: from now on, not only once it goes back
    if (each || entry->info.guest_size > 64_KB || GtsCpuWritebackNow(entry)) {
        if (std::ranges::find(writebacks, entry) == writebacks.end()) {
            writebacks.push_back(const_cast<Native::ImageEntry*>(entry));
        }
        return true;
    }
    // Pictures of the same size at the same memory each write all of it: only the last one drawn
    // counts, and goes last.
    std::erase_if(frame_writebacks, [&](const Native::ImageEntry* other) {
        return other->info.guest_address == entry->info.guest_address &&
               other->info.guest_size == entry->info.guest_size;
    });
    frame_writebacks.push_back(const_cast<Native::ImageEntry*>(entry));
    return true;
}

// PERF-GT7-044: work that writes memory a waiting picture covers comes after that picture, as the
// game ordered them; written back at the frame's end, the picture would overwrite the newer bytes.
// It goes at the next global barrier, before that work, and the bytes the work leaves stay right.
void NativeRenderer::WritebacksBefore(VAddr address, u64 size) {
    // FIX-GT7-040: a picture moved here when its frame ended counts too: unnoticed, it reached the
    // region only at the region's next use, over what this work writes.
    if (std::ranges::any_of(writebacks, [&](const Native::ImageEntry* entry) {
            const VAddr begin = entry->info.guest_address;
            return address + std::max<u64>(size, 1) > begin && begin + entry->info.guest_size > address;
        })) {
        writebacks_due = true;
    }
    std::erase_if(frame_writebacks, [&](Native::ImageEntry* entry) {
        const VAddr begin = entry->info.guest_address;
        if (address + std::max<u64>(size, 1) <= begin || begin + entry->info.guest_size <= address) {
            return false;
        }
        if (std::ranges::find(writebacks, entry) == writebacks.end()) {
            writebacks.push_back(entry);
        }
        writebacks_due = true;
        return true;
    });
}

void NativeRenderer::WritebacksBefore(DrawBindings& b) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::WritebacksBefore}; // DIAG-SGT-023
    if (b.failed) return;
    if (b.gpu_writes.empty()) return;
    for (const auto& [address, size] : b.gpu_writes) CardWrites::Note(address, size, frame); // FIX-GT7-458
    bool needs_region_writeback = false;
    if (NativeRegionWritebackEnabled()) for (const auto [address, size] : b.gpu_writes) {
        if (!size) continue;
        if (address > UINT64_MAX - size) {
            ASSERT_MSG(false, "native writeback range overflow");
            b.failed = true;
            return;
        }
        const VAddr end = address + size;
        auto it = regions.upper_bound(address);
        if (it != regions.begin() && std::prev(it)->second.end > address) --it;
        for (; it != regions.end() && it->second.begin < end && !needs_region_writeback; ++it) {
            const Region& region = it->second;
            const VAddr from = std::max(address, region.begin), to = std::min(end, region.end);
            if (from >= to) continue;
            if (NativeInplaceWritebackEnabled() && std::ranges::any_of(NativeInplaceRanges(),
                    [&](const auto& range) { return from < range.second && range.first < to; })) {
                needs_region_writeback = true;
                break;
            }
#ifdef RYGT_VR_DEV
            if (all_pages_recent) {
                needs_region_writeback = true;
                break;
            }
#endif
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
    if (needs_region_writeback && in_async && hold_round) { // PERF-GT7-833: no plan for a further job of the round
        const auto& open = Ctx().stream.open_writeback;
        b.joins_writeback = open && std::ranges::equal(open->writes, b.gpu_writes) && RegionPlanValid(*open);
    }
    if (needs_region_writeback && !b.joins_writeback) {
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
            RefreshRegionAfterSide(*region, address, size);
        }
    }
}

// FIX-GT7-041: a picture larger than NAT-112's drawn in the memory the CPU reads goes back in this
// submission, before the fence the CPU waits for. GT7 saves a car's thumbnail this way: it copies
// the finished 1920x1080 picture into two 1920x540 targets there, waits for the GPU and encodes
// them to PNG, so the saved thumbnail held what that memory held before: black. GT7 draws few such
// pictures: ten in a session with one customization. SHADGT_NATIVE_WRITEBACK_CPU=0: as before.
void NativeRenderer::WritebackForCpu(const Native::ImageEntry* entry) {
    static constinit Common::ReadOnce<bool> on_once;
    const bool on = on_once([] {
        const char* env = std::getenv("SHADGT_NATIVE_WRITEBACK_CPU");
        return !(env && env[0] == '0');
    });
    if (!on || entry->info.guest_address < InplaceFrom() ||
        std::ranges::find(writebacks, entry) != writebacks.end()) {
        return;
    }
    writebacks.push_back(const_cast<Native::ImageEntry*>(entry));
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
    if (writebacks.empty() || !Ctx().stream.list || in_async) {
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
    GpuNote(s, [&](std::string& note) { // DIAG-GT7-749
        for (const auto* e : writebacks) {
            note += fmt::format(" wb {:x} {}x{}x{} {} {}KB", e->info.guest_address, e->info.size.width, e->info.size.height,
                                e->info.resources.layers, vk::to_string(e->info.pixel_format), e->info.guest_size >> 10);
        }
    });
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
            if (RytyVr::InPlaceWatch::g_on) RytyVr::InPlaceWatch::Written(address, size); // DIAG-GT7-762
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
            for (auto it = plan_lo < plan_hi ? FirstRegion(plan_lo) : regions.end();
                 it != regions.end() && it->second.begin < plan_hi; ++it) {
                Region& region = it->second;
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
        // PERF-GT7-720: no refresh copies them in again, so the compute queue has to wait for these copies.
        // Whole pages: its own refresh of a page the CPU wrote copies the picture's part there from guest memory.
        for (size_t i = 0; HeldDownloadsOn() && i < deferred.size(); ++i) {
            if (deferred[i].copies.empty()) continue;
            NoteRegionCopy(Common::AlignDown(deferred_ranges[i].first, 4096),
                           Common::AlignUp(deferred_ranges[i].second, 4096));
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
            try {
              {
                std::scoped_lock lock{region_dirty_mutex};
                for (const auto& copy : plan.linear) for (u32 row = 0; row < copy.height; ++row) {
                    const VAddr from = address + copy.range_offset + u64(row) * copy.pitch * texel_bytes;
                    const VAddr to = from + u64(copy.width) * texel_bytes;
                    for (auto it = FirstRegion(from); // PERF-SGT-031: was every region, each row
                         it != regions.end() && it->second.begin < to; ++it) {
                        Region& region = it->second;
                        const VAddr begin = std::max(from, region.begin), end = std::min(to, region.end);
                        for (VAddr page = Common::AlignDown(begin, 4096); begin < end && page < end; page += 4096) {
                            region.MarkDownloadPage(page, dedup_download_pages);
                            diag_region_marks[3].fetch_add(1, std::memory_order_relaxed); // DIAG-GTS-411
                            Native::AddPageDownloadRange(downloaded_ranges[page], std::max(begin, page),
                                                         std::min(end, page + 4096));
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
                             page < std::min(to, mirror.end); page += 4096) mirror.dirty_pages.push_back(page);
                    }
                }
            } catch (...) {
                // The command stream is already mutated and cannot safely be resumed.
                std::terminate();
            }
            NATIVE_DIAGNOSTIC(++stats.writebacks);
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
            if (!plan.scatter.empty() || !plan.copies.empty()) {
                // GTS consumes the downloaded bytes in its native region. They are copied in
                // once the batch is finished (PERF-GTS-462: for the whole batch at once).
                try {
                    deferred.push_back({vk::Buffer{Handle<VkBuffer_T>(plan.out->NativeHandle())},
                                        std::move(plan.scatter), std::move(plan.copies), in_video,
                                        in_video_delta});
                    deferred_ranges.emplace_back(address, address + size);
                } catch (...) {
                    std::terminate(); // the command stream is already mutated
                }
                if (copy_each) flush_deferred();
            }
            // NAT-146: regions over the picture's memory copy it in before their next use.
            if (RegionOver(address, size)) {
                // PERF-GT7-720: the copies above bring the regions up to date; the picture is only kept in mind
                // for a CPU write in its pages. Not where shaders write guest memory in place under a region.
                const bool hold = HeldDownloadsOn() && !ListedInPlace(address, size) &&
                                  std::ranges::none_of(NativeInplaceRanges(), [&](const auto& range) {
                                      return address < range.second && address + size > range.first;
                                  });
                if (hold && HeldDownloads() == HeldMode::Compare) {
                    held_pictures[held_picture_count++ % held_pictures.size()] = {
                        address, size, frame, entry->info.size.width, entry->info.size.height};
                }
                std::scoped_lock lock{region_dirty_mutex};
                for (auto it = FirstRegion(address); // PERF-SGT-031
                     it != regions.end() && it->second.begin < address + size; ++it) {
                    Region& region = it->second;
                    const VAddr from = std::max(address, region.begin);
                    const VAddr to = std::min(address + size, region.end);
                    if (hold) {
                        Native::AddPageDownloadRange(region.held_downloads, from, to);
                        continue;
                    }
                    for (VAddr page = Common::AlignDown(from, 4096); from < to && page < to; page += 4096) {
                        region.MarkDownloadPage(page, dedup_download_pages);
                        diag_region_marks[4].fetch_add(1, std::memory_order_relaxed); // DIAG-GTS-411
                        Native::AddPageDownloadRange(downloaded_ranges[page], std::max(from, page),
                                                     std::min(to, page + 4096));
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
                }
            }
        } else {
            UNREACHABLE_MSG("native image download recording failed");
        }
        s.keep.push_back(std::move(plan.out));
        for (auto& part : plan.imports) s.imported_view_leases.push_back(std::move(part.lease));
    }
    flush_deferred(true);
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
    if (in_async) {
        return; // FEAT-GT7-300: it uses no pictures; the graphics list prepares them
    }
    const bool init = device->PendingImageInit();
    trace.Next(1);
    registry->SetUploadFrame(frame); // PERF-GTS-384
    // PERF-SGT-467
    const auto stale = [&](const Native::ImageEntry* entry) {
        return entry && entry->from_cpu && registry->UploadDue(*entry);
    };
    const bool uploads = std::ranges::any_of(sampled, stale) ||
                         std::ranges::any_of(stored, stale) || registry->HasPendingUploads();
    if (!init && !uploads) {
        return;
    }
    Stream& s = Ctx().stream;
    trace.Next(2);
    EndRendering();
    if (init) {
        trace.Next(3);
        device->RecordPendingImageInit(*s.list);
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
}

void NativeRenderer::ChunkFlushCheck() {
    // Long lists are run and submitted as they grow, so the GPU starts on them (as the old
    // path's SubmitChunkIfNeeded does).
    if (in_async) {
        return; // FEAT-GT7-300: submitted when its guest submission ends
    }
    if (Ctx().stream.commands >= SpliceAfter) {
        Splice();
        r.scheduler.Flush();
        return;
    }
    // PERF-SGT-450: an idle GPU is fed lists of 128 commands or more, not 32. Each feed ends the
    // list and submits it, and the next list begins with a full barrier: in GT7's cockpit view
    // (~3,000 draws a frame, the recorder the bottleneck) ~80 a frame, now ~15 (~70 fewer list
    // starts and full barriers a frame). Tokyo replay, RTX 4070 laptop, in-run A/B over 4 min:
    // frame time -0.6 +- 0.6 ms, GPU busy -0.9 +- 0.4 ms. SHADGT_FEED_GPU_MIN=32: as before.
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
    static const u64 ahead = [] { // one list on the card and one behind it
        const char* env = std::getenv("SHADGT_FEED_GPU_AHEAD");
        return env && env[0] == '1' ? u64{2} : u64{1};
    }();
    if (tick > ahead && r.scheduler.IsOwnDone(tick - ahead)) { // (PERF-SGT-496: whatever the second queue does)
        Splice();
        r.scheduler.Flush();
    }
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
    static constinit Common::ReadOnce<char> mode_once;
    const char mode = mode_once([] {
        const char* env = std::getenv("SHADGT_NATIVE_NO_REUSE");
        return env && env[0] >= '1' && env[0] <= '3' ? env[0] : '0';
    });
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
    const bool reuse_enabled = FlatUploadReuseEnabled() && !in_async;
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
        std::scoped_lock lock{pool_mutex};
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
    {
        std::shared_lock lock{buffer_map_mutex};
        auto it = regions.upper_bound(address);
        if (it != regions.begin()) {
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

} // namespace Vulkan
