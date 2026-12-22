// REFACTOR-SGT-308: NativeRenderer's mirror verification, frame dumps and reports, moved from vk_rasterizer_native.cpp.
#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"

namespace Vulkan {


u64 NativeRenderer::MirrorVerifyBudget() {
    static const u64 budget = [] {
        const char* env = std::getenv("SHADGT_NATIVE_MIRROR_VERIFY");
        return env && *env ? std::strtoull(env, nullptr, 10) * 1_MB : u64{0};
    }();
    return budget;
}

void NativeRenderer::VerifyMirrors() {
#if !defined(NDEBUG)
    // FIX-176 (diagnosis, SHADGT_NATIVE_MIRROR_VERIFY=<MB a frame>): guest memory under the mirrors,
    // a few MB a frame, hashed per 64 KB granule and compared with the hash taken the last time;
    // a change no CPU write fault or copy-in accounts for means the mirror went stale unseen (the
    // tunnel explosions went away with SHADGT_NATIVE_MIRRORS=0). Such granules are logged and
    // copied in again.
    const u64 budget = MirrorVerifyBudget();
    if (budget == 0 || mirrors.empty()) {
        return;
    }
    SortRegionWrites();
    static thread_local std::vector<u8> scratch(MirrorGranule);
    u64 hashed = 0;
    u32 changed = 0;
    auto it = mirrors.lower_bound(mirror_verify_cursor);
    for (u32 visited = 0; hashed < budget && visited < 2 * mirrors.size() + 2; ++visited) {
        if (it == mirrors.end()) {
            it = mirrors.begin();
            mirror_verify_cursor = 0;
            if (it == mirrors.end()) {
                break;
            }
        }
        Mirror& mirror = it->second;
        const u64 granules = (mirror.end - mirror.begin + MirrorGranule - 1) / MirrorGranule;
        if (mirror.hashes.size() != granules) {
            mirror.hashes.assign(granules, 0);
        }
        u64 g = mirror_verify_cursor > mirror.begin && mirror_verify_cursor < mirror.end
                    ? (mirror_verify_cursor - mirror.begin) / MirrorGranule
                    : 0;
        for (; g < granules && hashed < budget; ++g) {
            const VAddr from = mirror.begin + g * MirrorGranule;
            const u64 size = std::min<u64>(MirrorGranule, mirror.end - from);
            bool dirty;
            {
                std::scoped_lock books{write_books_mutex}; // FEAT-SGT-079
                dirty = std::ranges::any_of(mirror.dirty_pages, [&](VAddr page) {
                    return page >= from && page < from + size;
                });
            }
            if (dirty) {
                mirror.hashes[g] = 0; // copied in at the next use, hashed again after
                continue;
            }
            if (!Core::RytyMemory::GuardedCopy(scratch.data(), reinterpret_cast<const void*>(from),
                                               size)) {
                continue;
            }
            const u64 hash = XXH3_64bits(scratch.data(), size) | 1;
            hashed += size;
            if (mirror.hashes[g] != 0 && mirror.hashes[g] != hash) {
                // A CPU write that faulted just now is no news: it waits in the pending writes
                // (not sorted here: sorting can drop this very mirror).
                bool pending = false;
                {
                    std::scoped_lock lock{region_dirty_mutex};
                    pending = std::ranges::any_of(pending_region_writes, [&](const auto& w) {
                        return w.first < from + size && w.second > from;
                    });
                }
                if (pending) {
                    mirror.hashes[g] = 0;
                    continue;
                }
                ++changed;
                NATIVE_DIAGNOSTIC(++stats.mirror_untrapped);
                static std::atomic<u32> logged{};
                if (Sample(logged)) {
                    LOG_WARNING(Render_Vulkan,
                                "FIX-176: mirror {:#x}+{:#x} granule {:#x}+{:#x} changed with no "
                                "CPU write seen (frame {}, mirror last used frame {})",
                                mirror.begin, mirror.end - mirror.begin, from, size, frame,
                                mirror.used_frame);
                }
                {
                    std::scoped_lock books{write_books_mutex}; // FEAT-SGT-079
                    for (VAddr page = from; page < from + size; page += 4096) {
                        mirror.dirty_pages.push_back(page); // copied in again at the next use
                    }
                    mirror.dirty_any.Set(true);
                }
                if (map_count) { // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1)
                    std::vector<VAddr> map_pages;
                    for (VAddr page = from; page < from + size; page += 4096) map_pages.push_back(page);
                    MapPagesSet(MapMirrorDirty, std::move(map_pages));
                }
                mirror.hashes[g] = 0;
                continue;
            }
            mirror.hashes[g] = hash;
        }
        if (g >= granules) {
            ++it;
            mirror_verify_cursor = it == mirrors.end() ? 0 : it->first;
        } else {
            mirror_verify_cursor = mirror.begin + g * MirrorGranule;
        }
    }
    if (changed != 0) {
        ++buffer_hard_generation; // PERF-GT7-047 // FEAT-SGT-079 (free45): the hard generation first
        std::atomic_thread_fence(std::memory_order_release);
        ++buffer_generation; // OPT-003: memos see the dirty pages
        Native::MemoCountNow(Native::MemoMoveHard); // FEAT-SGT-084
    }
#endif
}

void NativeRenderer::ProbeDisplay(const Native::ImageEntry& entry) {
#if !defined(NDEBUG)
    // FIX-175 (diagnosis, SHADGT_NATIVE_WATCH_DISPLAY=x,y,w,h): a rectangle of each picture the
    // presenter shows, read back from the GPU: the mean brightness of its top, middle and bottom
    // thirds, one line per presented frame (single-frame glitches stand out against their
    // neighbours; the game's working targets are no good for that, the next frame's work may
    // already have cleared them when a probe runs).
    static const std::array<u32, 4> rect = [] {
        std::array<u32, 4> r{};
        if (const char* env = Common::DiagEnv("SHADGT_NATIVE_WATCH_DISPLAY"); env && *env) {
            std::sscanf(env, "%u,%u,%u,%u", &r[0], &r[1], &r[2], &r[3]);
        }
        return r;
    }();
    if (rect[2] == 0 || rect[3] < 3 || !entry.image) {
        return;
    }
    const u64 done = r.scheduler.GetWorkSemaphore()->KnownGpuTick();
    for (auto it = display_probes.begin(); it != display_probes.end();) {
        if (it->tick > done) {
            ++it;
            continue;
        }
        const u8* bytes = it->buffer->Mapped();
        const u32 w = rect[2], third = rect[3] / 3;
        std::array<double, 3> part{};
        for (u32 band = 0; band < 3; ++band) {
            for (u64 y = u64(band) * third; y < u64(band + 1) * third; ++y) {
                for (u64 x = 0; x < w; ++x) {
                    u32 word;
                    std::memcpy(&word, bytes + (y * w + x) * 4, 4);
                    part[band] += double((word & 1023) + ((word >> 10) & 1023) +
                                         ((word >> 20) & 1023)) / (3.0 * 1023.0);
                }
            }
            part[band] /= double(third) * w;
        }
        LOG_WARNING(Render_Vulkan, "FIX-175 display: frame {} {:#x} thirds: {:.4f} {:.4f} {:.4f}",
                    it->frame, it->address, part[0], part[1], part[2]);
        // FIX-182 (diagnosis): a frame much darker than the one before in two bands or more is
        // saved with that one (raw A2B10G10R10, user\log\glitch_<frame>_<now|before>.raw).
        u32 darker = 0;
        for (u32 band = 0; band < 3; ++band) {
            darker += display_last_part[band] > 0.03 && part[band] < 0.45 * display_last_part[band];
        }
        if (darker >= 2 && display_glitch_dumps < 12 && !display_last_bytes.empty()) {
            ++display_glitch_dumps;
            const auto dir = Common::FS::GetUserPath(Common::FS::PathType::LogDir);
            const auto save = [&](const char* name, const u8* data) {
                const auto path = dir / fmt::format("glitch_{}_{}_{}x{}.raw", it->frame, name, w,
                                                    rect[3]);
                if (std::FILE* file = std::fopen(path.string().c_str(), "wb")) {
                    std::fwrite(data, 1, u64(w) * rect[3] * 4, file);
                    std::fclose(file);
                }
            };
            save("now", bytes);
            save("before", display_last_bytes.data());
            LOG_WARNING(Render_Vulkan, "FIX-182: frame {} saved (darker than the one before)",
                        it->frame);
        }
        display_last_part = part;
        display_last_bytes.assign(bytes, bytes + u64(w) * rect[3] * 4);
        it = display_probes.erase(it);
    }
    const auto& desc = entry.image->Desc();
    if (display_probes.size() >= 16 || rect[0] + rect[2] > desc.width ||
        rect[1] + rect[3] > desc.height || entry.info.num_bits != 32) {
        return;
    }
    auto buffer = device->CreateBuffer({.size = u64(rect[2]) * rect[3] * 4,
                                        .usage = Native::Rhi::BufferUsageStorage |
                                                 Native::Rhi::BufferUsageTransferDst,
                                        .memory = Native::Rhi::MemoryKind::Readback,
                                        .name = "display probe"});
    if (!buffer || !buffer->Mapped()) {
        return;
    }
    Begin();
    GlobalBarrier();
    Ctx().stream.cmd.copyImageToBuffer(
        vk::Image{Handle<VkImage_T>(entry.image->NativeHandle())}, vk::ImageLayout::eGeneral,
        vk::Buffer{Handle<VkBuffer_T>(buffer->NativeHandle())},
        vk::BufferImageCopy{.bufferOffset = 0,
                            .imageSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor,
                                              .mipLevel = 0,
                                              .baseArrayLayer = 0,
                                              .layerCount = 1},
                            .imageOffset = {s32(rect[0]), s32(rect[1]), 0},
                            .imageExtent = {rect[2], rect[3], 1}});
    display_probes.push_back({std::move(buffer), r.scheduler.CurrentTick() + 1,
                              u64(rect[2]) * rect[3] * 4, frame, 0, rect[2], rect[3], true,
                              entry.info.guest_address});
#endif
}

void NativeRenderer::SnapPass(const Targets& targets) {
    // DIAG-226 (diagnosis, SHADGT_DUMP_PASS_SNAPS=<hex address>[,<hex address>...]): in a dumped frame,
    // each time a pass starts that draws into one of those colour targets, a copy of the targets as
    // they are then (what the passes before left), written with the dump as
    // snap_<n>_<address>_<w>x<h>_<format>.bin.
    static const std::vector<VAddr> watched = [] {
        std::vector<VAddr> list;
        const char* env = Common::DiagEnv("SHADGT_DUMP_PASS_SNAPS");
        for (const char* at = env; at && *at;) {
            char* end = nullptr;
            const VAddr address = std::strtoull(at, &end, 16);
            if (end == at) {
                break;
            }
            list.push_back(address);
            at = *end == ',' ? end + 1 : end;
        }
        return list;
    }();
    if (watched.empty() || pass_snaps.size() >= 160) {
        return;
    }
    const std::array<const Native::ImageEntry*, 3> key{targets.colors[0], targets.colors[1],
                                                       targets.depth};
    if (key == last_snap_key) {
        return;
    }
    last_snap_key = key;
    const u32 index = pass_snap_index++;
    for (u32 cb = 0; cb < 2; ++cb) {
        const auto* entry = targets.colors[cb];
        if (!entry || !entry->image ||
            std::find(watched.begin(), watched.end(), entry->info.guest_address) ==
                watched.end()) {
            continue;
        }
        const auto& desc = entry->image->Desc();
        const u32 texel = std::max(entry->info.num_bits / 8, 1u);
        const u64 size = u64(desc.width) * desc.height * texel;
        auto buffer = device->CreateBuffer({.size = size,
                                            .usage = Native::Rhi::BufferUsageStorage |
                                                     Native::Rhi::BufferUsageTransferDst,
                                            .memory = Native::Rhi::MemoryKind::Readback,
                                            .name = "pass snapshot"});
        if (!buffer || !buffer->Mapped()) {
            continue;
        }
        Stream& s = Begin();
        if (s.rendering) {
            EndRendering();
        }
        GlobalBarrier();
        s.cmd.copyImageToBuffer(
            vk::Image{Handle<VkImage_T>(entry->image->NativeHandle())}, vk::ImageLayout::eGeneral,
            vk::Buffer{Handle<VkBuffer_T>(buffer->NativeHandle())},
            vk::BufferImageCopy{.bufferOffset = 0,
                                .imageSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor,
                                                  .mipLevel = 0,
                                                  .baseArrayLayer = 0,
                                                  .layerCount = 1},
                                .imageOffset = {0, 0, 0},
                                .imageExtent = {desc.width, desc.height, 1}});
        GlobalBarrier();
        pass_snaps.push_back({std::move(buffer),
                              fmt::format("snap_{:03}_{:x}_{}x{}_{}.bin", index,
                                          entry->info.guest_address, desc.width, desc.height,
                                          u32(desc.format))});
    }
}

void NativeRenderer::SnapProgramMips(std::span<const Shader::Info* const> stages,
                                     const DrawBindings& b) {
    // DIAG-234 (diagnosis): in a dumped frame, every mip of the mipmapped textures in GT7's
    // per-frame memory that draws with SHADGT_DIAG_STAGE_TEXTURES's program sample, as uploaded
    // for them (snap_pyr_<address>_m<mip>_<w>x<h>.bin), once each.
    static const u64 program = [] {
        const char* env = Common::DiagEnv("SHADGT_DIAG_STAGE_TEXTURES");
        return env && *env ? u64(std::strtoull(env, nullptr, 16)) : u64{0};
    }();
    if (program == 0 || !r.FrameDumpCollecting() || pass_snaps.size() >= 160 ||
        !std::ranges::any_of(stages, [](const Shader::Info* stage) {
            return stage && stage->pgm_hash == program;
        })) {
        return;
    }
    for (const auto* entry : b.sampled) {
        if (!entry || !entry->image || entry->info.resources.levels < 2 ||
            entry->info.guest_address < 0x200000000 || entry->info.guest_address >= 0x208000000 ||
            std::ranges::any_of(pass_snaps, [&](const PassSnap& snap) {
                return snap.name.starts_with(
                    fmt::format("snap_pyr_{:x}_", entry->info.guest_address));
            })) {
            continue;
        }
        const auto& desc = entry->image->Desc();
        const u32 texel = std::max(entry->info.num_bits / 8, 1u);
        Stream& s = Begin();
        if (s.rendering) {
            EndRendering();
        }
        GlobalBarrier();
        for (u32 mip = 0; mip < entry->info.resources.levels; ++mip) {
            const u32 w = std::max(desc.width >> mip, 1u);
            const u32 h = std::max(desc.height >> mip, 1u);
            auto buffer = device->CreateBuffer({.size = u64(w) * h * texel,
                                                .usage = Native::Rhi::BufferUsageStorage |
                                                         Native::Rhi::BufferUsageTransferDst,
                                                .memory = Native::Rhi::MemoryKind::Readback,
                                                .name = "pyramid snapshot"});
            if (!buffer || !buffer->Mapped()) {
                continue;
            }
            s.cmd.copyImageToBuffer(
                vk::Image{Handle<VkImage_T>(entry->image->NativeHandle())},
                vk::ImageLayout::eGeneral, vk::Buffer{Handle<VkBuffer_T>(buffer->NativeHandle())},
                vk::BufferImageCopy{.bufferOffset = 0,
                                    .imageSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor,
                                                      .mipLevel = mip,
                                                      .baseArrayLayer = 0,
                                                      .layerCount = 1},
                                    .imageOffset = {0, 0, 0},
                                    .imageExtent = {w, h, 1}});
            pass_snaps.push_back({std::move(buffer),
                                  fmt::format("snap_pyr_{:x}_m{}_{}x{}.bin",
                                              entry->info.guest_address, mip, w, h)});
        }
        GlobalBarrier();
    }
}

void NativeRenderer::DumpFrame(const std::filesystem::path& dir) {
#if !defined(NDEBUG) || defined(SHADGT_DIAGNOSTICS)
    Native::LockTime::Lock lock{mutex, Native::LockTime::SiteOther}; // FEAT-SGT-079 (LOCKTIME)
    struct Readback {
        const Native::ImageEntry* entry;
        std::unique_ptr<Native::Rhi::Buffer> buffer;
        u64 size;
        u32 index;
        u32 mip;
    };
    std::vector<Readback> readbacks;
    std::vector<std::unique_ptr<Native::Rhi::Image>> resolved_images;
    std::vector<std::unique_ptr<Native::Rhi::ImageView>> resolved_views;
    Stream& s = Begin();
    GlobalBarrier();
    // NAT-123: the sampled GPU-written textures follow the targets (named tex_<key>).
    std::vector<std::pair<const Native::ImageEntry*, std::string>> jobs;
    {
        u32 order = 0;
        for (const auto* entry : dump_entries) {
            jobs.emplace_back(entry, fmt::format("{:03}_{:x}_{}x{}_{}{}.bin", order++,
                                                 entry->info.guest_address,
                                                 entry->image ? entry->image->Desc().width : 0,
                                                 entry->image ? entry->image->Desc().height : 0,
                                                 entry->image ? u32(entry->image->Desc().format)
                                                              : 0,
                                                 entry->info.props.is_depth ? "_depth" : ""));
        }
        std::string list;
        for (const auto& [key, entry] : dump_textures) {
            u32 sources;
            {
                std::scoped_lock lock{const_cast<Native::ImageEntry*>(entry)->sources_mutex};
                sources = u32(entry->sources.size());
            }
            const auto& info = entry->info;
            // FIX-153 (diagnosis): what guest memory holds there, and whether the GPU writes it
            // in a region.
            std::array<u32, 4> head{};
            const bool readable = Core::RytyMemory::GuardedCopy(
                head.data(), reinterpret_cast<const void*>(info.guest_address), sizeof(head));
            const Region* region =
                RegionOver(info.guest_address, std::max<u64>(info.guest_size, 1));
            // The bytes there now against the bytes last uploaded (NAT-109's hash).
            u64 hash_now = 0;
            const u64 size = info.guest_size;
            if (size != 0 && size <= (4ull << 20) && r.memory->IsValidMapping(info.guest_address) &&
                r.memory->ClampRangeSize(info.guest_address, size) == size &&
                Native::ReadablePrefix(reinterpret_cast<const void*>(info.guest_address), size) ==
                    size) {
                hash_now = Core::HashGuestBytes(info.guest_address, size) | 1;
            }
            list += fmt::format("{} -> {} {:#x} {}x{} mips {} layers {} {}, {} sources, "
                                "version {}{}; memory {}; {}; uploads {}, stale {}; "
                                "total uploads {} kind {}, tiled {} mode {} bits {} size {:#x}; "
                                "hash now {:016x} uploaded {:016x}{}{}\n",
                                key, entry->from_cpu ? "texture" : "target", info.guest_address,
                                info.size.width, info.size.height, info.resources.levels,
                                info.resources.layers, vk::to_string(info.pixel_format), sources,
                                entry->write_version.load(),
                                info.num_samples > 1 ? " (multisampled, not dumped)" : "",
                                readable ? fmt::format("{:08x} {:08x} {:08x} {:08x}", head[0],
                                                       head[1], head[2], head[3])
                                         : std::string{"unreadable"},
                                region ? fmt::format("in region {:#x}+{:#x}", region->begin,
                                                     region->end - region->begin)
                                       : std::string{"no region"},
                                entry->upload_count.load(), entry->needs_upload.load(),
                                entry->total_uploads.load(), entry->upload_kind,
                                info.props.is_tiled, u32(info.tile_mode), info.num_bits, size,
                                hash_now, entry->content_hash,
                                hash_now && entry->content_hash && hash_now != entry->content_hash
                                    ? " CHANGED"
                                    : "",
                                [&] { // FIX-GT7-027
                                    const int differing =
                                        registry->LayersDifferingFromUpload(*entry);
                                    return differing < 0
                                               ? std::string{}
                                               : fmt::format("; layers differing from their "
                                                             "upload {} of {}",
                                                             differing, info.resources.layers);
                                }());
            jobs.emplace_back(entry, fmt::format("tex_{}{}.bin", key,
                                                 info.props.is_depth ? "_depth" : ""));
        }
        if (std::FILE* file = std::fopen((dir / "textures.txt").string().c_str(), "w")) {
            std::fwrite(list.data(), 1, list.size(), file);
            std::fclose(file);
        }
    }
    u64 extra_bytes=0, total_readback_bytes=0;
    constexpr u64 TraceReadbackBudget=128ull<<20;
    struct RegionReadback {
        std::unique_ptr<Native::Rhi::Buffer> buffer;
        std::vector<u8> guest;
        std::string stem;
        bool guest_readable;
        u64 size;
    };
    std::vector<RegionReadback> region_readbacks;
    std::string region_manifest;
    // Prioritize small CPU-backed sampled textures before the image readback budget is spent.
    // These guest bytes are observed during this dump, not at texture upload time.
    for (const auto& [key, entry] : dump_textures) {
        const u64 address = entry->info.guest_address;
        const u64 size = entry->info.guest_size;
        if (!entry->from_cpu || !entry->image || !size || size > (4ull << 20) ||
            size > std::numeric_limits<u64>::max() - address) {
            continue;
        }
        const u64 end = address + size;
        auto it = regions.upper_bound(address);
        if (it != regions.begin()) --it;
        for (; it != regions.end() && it->second.begin < end; ++it) {
            const Region& region = it->second;
            const u64 begin = std::max(address, region.begin);
            const u64 limit = std::min(end, region.end);
            if (begin >= limit || !region.buffer) continue;
            const u64 offset = begin - region.begin;
            const u64 bytes = limit - begin;
            const std::string stem = fmt::format("region-{}-{:x}", key, begin);
            region_manifest += fmt::format("{} texture={:#x}+{:#x} region={:#x}..{:#x} "
                                           "slice={:#x}+{:#x}",
                                           stem, address, size, region.begin, region.end,
                                           offset, bytes);
            region_manifest += " dirty_pages=";
            bool has_dirty = false;
            {
                std::scoped_lock books{write_books_mutex}; // FEAT-SGT-079
                for (const VAddr page : region.dirty_pages) {
                    if (page < limit && page + 4096 > begin) {
                        region_manifest += fmt::format("{:#x},", page);
                        has_dirty = true;
                    }
                }
            }
            if (!has_dirty) region_manifest += "none";
            {
                std::scoped_lock dirty_lock{region_dirty_mutex};
                region_manifest += " snapshots=";
                bool has_snapshot = false;
                for (const auto& [page, snapshot] : page_snapshots) {
                    if (snapshot && page < limit && page + 4096 > begin) {
                        region_manifest += fmt::format("{:#x},", page);
                        has_snapshot = true;
                    }
                }
                if (!has_snapshot) region_manifest += "none";
                region_manifest += " pending_writes=";
                bool has_pending = false;
                for (const auto& [first, last] : pending_region_writes) {
                    if (first < limit && last > begin) {
                        region_manifest += fmt::format("{:#x}..{:#x},", first, last);
                        has_pending = true;
                    }
                }
                if (!has_pending) region_manifest += "none";
            }
            if ((offset | bytes) & 3) {
                region_manifest += " status=unaligned\n";
                continue;
            }
            if (bytes > TraceReadbackBudget - total_readback_bytes) {
                region_manifest += " status=budget\n";
                continue;
            }
            auto buffer = device->CreateBuffer({.size = bytes,
                .usage = Native::Rhi::BufferUsageTransferDst,
                .memory = Native::Rhi::MemoryKind::Readback, .name = "scene trace region"});
            if (!buffer || !buffer->Mapped()) {
                region_manifest += " status=allocation_failed\n";
                continue;
            }
            std::vector<u8> guest(bytes);
            const bool readable = Core::RytyMemory::GuardedCopy(
                guest.data(), reinterpret_cast<const void*>(begin), bytes);
            s.cmd.copyBuffer(vk::Buffer{Handle<VkBuffer_T>(region.buffer->NativeHandle())},
                             vk::Buffer{Handle<VkBuffer_T>(buffer->NativeHandle())},
                             vk::BufferCopy{.srcOffset = offset, .dstOffset = 0, .size = bytes});
            total_readback_bytes += bytes;
            region_manifest += fmt::format(" status=queued guest={}\n",
                                           readable ? "read" : "unreadable");
            region_readbacks.push_back({std::move(buffer), std::move(guest), stem, readable, bytes});
        }
    }
    if (auto* file = std::fopen((dir / "region-manifest.txt").string().c_str(), "w")) {
        std::fwrite(region_manifest.data(), 1, region_manifest.size(), file);
        std::fclose(file);
    }
    const bool full_capture = VideoCore::FullFrameDump();
    u32 written_images = 0;
    const auto flush_readbacks = [&] {
        const vk::MemoryBarrier2 to_host{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eHost,
            .dstAccessMask = vk::AccessFlagBits2::eHostRead,
        };
        s.cmd.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount=1, .pMemoryBarriers=&to_host});
        Splice();
        r.scheduler.Finish();
        for (const auto& readback : readbacks) {
            const auto& name = jobs[readback.index].second;
            const auto path = dir / (readback.mip == 0 ? name :
                std::filesystem::path(name).stem().string() + fmt::format("_mip{}.bin", readback.mip));
            readback.buffer->Invalidate();
            if (std::FILE* out = std::fopen(path.string().c_str(), "wb")) {
                const auto bytes = std::fwrite(readback.buffer->Mapped(), 1, readback.size, out);
                const int closed = std::fclose(out);
                if (bytes == readback.size && closed == 0) {
                    ++written_images;
                    continue;
                }
            }
            LOG_ERROR(Render_Vulkan, "Frame capture: could not write {}", path.string());
        }
        readbacks.clear();
    };
    std::string mip_manifest="file,address,mip,width,height,depth,layers,unit_bytes,compressed,bytes,status,version,format,depth_aspect\n";
    u32 index=0;
    for(const auto& [entry,name]:jobs){
        const u32 order=index++;
        if(!entry->image)continue;
        const auto& desc=entry->image->Desc();
        const bool block=entry->info.props.is_block;
        const u32 unit=entry->info.props.is_depth?(u32(desc.format)==u32(vk::Format::eD16Unorm)?2u:4u):std::max(entry->info.num_bits/8,1u);
        const u32 layers=desc.dim==Native::Rhi::ImageDim::D3?1u:std::max(desc.layers,1u);
        for(u32 mip=0;mip<std::min(desc.mips,32u);++mip){
            const auto l=SceneTrace::Layout(desc.width,desc.height,desc.dim==Native::Rhi::ImageDim::D3?desc.depth:1u,layers,mip,unit,block);
            const std::string file=mip==0?name:std::filesystem::path(name).stem().string()+fmt::format("_mip{}.bin",mip);
            const char* status="queued";
            if(desc.samples!=1)status="skipped_msaa";
            else if(!(desc.usage & Native::Rhi::ImageUsageTransferSrc))status="skipped_no_transfer_src";
            else if(!l.bytes)status="skipped_layout";
            else if(!full_capture && mip>0 && l.bytes>(64ull<<20)-extra_bytes)status="skipped_extra_mip_budget";
            else if(!full_capture && l.bytes>TraceReadbackBudget-total_readback_bytes)status="skipped_total_readback_budget";
            if(std::string_view(status)!="queued"){
                mip_manifest+=fmt::format("{},{:#x},{},{},{},{},{},{},{},{},{},{},{},{}\n",file,entry->info.guest_address,mip,l.width,l.height,l.depth,l.layers,unit,block,l.bytes,status,entry->write_version.load(),u32(desc.format),bool(entry->info.props.is_depth));continue;
            }
            // Full captures keep all readable mips. Drain a batch before allocating the next
            // readback; a single subresource larger than the batch is drained on its own.
            if (full_capture && !readbacks.empty() &&
                l.bytes > TraceReadbackBudget - std::min(total_readback_bytes, TraceReadbackBudget)) {
                flush_readbacks();
                Begin();
                GlobalBarrier();
                total_readback_bytes = 0;
            }
            auto buffer=device->CreateBuffer({.size=l.bytes,.usage=Native::Rhi::BufferUsageTransferDst,.memory=Native::Rhi::MemoryKind::Readback,.name="scene trace mip"});
            if(!buffer || !buffer->Mapped())status="allocation_failed";
            else {
                if(mip>0)extra_bytes+=l.bytes;
                total_readback_bytes+=l.bytes;
                s.cmd.copyImageToBuffer(vk::Image{Handle<VkImage_T>(entry->image->NativeHandle())},vk::ImageLayout::eGeneral,
                    vk::Buffer{Handle<VkBuffer_T>(buffer->NativeHandle())},vk::BufferImageCopy{.bufferOffset=0,.bufferRowLength=l.row,.bufferImageHeight=l.rows,
                    .imageSubresource{.aspectMask=entry->info.props.is_depth?vk::ImageAspectFlagBits::eDepth:vk::ImageAspectFlagBits::eColor,.mipLevel=mip,.baseArrayLayer=0,.layerCount=l.layers},
                    .imageOffset={0,0,0},.imageExtent={l.width,l.height,l.depth}});
                readbacks.push_back({entry,std::move(buffer),l.bytes,order,mip});
            }
            mip_manifest+=fmt::format("{},{:#x},{},{},{},{},{},{},{},{},{},{},{},{}\n",file,entry->info.guest_address,mip,l.width,l.height,l.depth,l.layers,unit,block,l.bytes,status,entry->write_version.load(),u32(desc.format),bool(entry->info.props.is_depth));
        }
    }
    if(auto* f=std::fopen((dir/"mip-manifest.csv").string().c_str(),"w")){std::fwrite(mip_manifest.data(),1,mip_manifest.size(),f);std::fclose(f);}
    flush_readbacks();
    for (const auto& readback : region_readbacks) {
        readback.buffer->Invalidate();
        if (auto* file = std::fopen((dir / (readback.stem + "-gpu.bin")).string().c_str(), "wb")) {
            std::fwrite(readback.buffer->Mapped(), 1, readback.size, file);
            std::fclose(file);
        }
        if (readback.guest_readable) {
            if (auto* file = std::fopen((dir / (readback.stem + "-guest.bin")).string().c_str(), "wb")) {
                std::fwrite(readback.guest.data(), 1, readback.size, file);
                std::fclose(file);
            }
        }
    }
#ifndef NDEBUG
    g_pixel_trace.armed = false; // the next dump reads pixel-trace.txt again
    if (g_pixel_trace.rect && !g_pixel_trace.hashes.empty()) {
        // DIAG-GTS-429: draw i's rectangle is bytes [i*w*h*4, (i+1)*w*h*4) of pixel-trace.bin.
        const u64 stride = u64(g_pixel_trace.w) * g_pixel_trace.h * 4;
        {
            std::ofstream out{dir / "pixel-trace.txt"};
            out << fmt::format("rect target {:#x} x {} y {} w {} h {} draws {}\n",
                               g_pixel_trace.target, g_pixel_trace.x, g_pixel_trace.y,
                               g_pixel_trace.w, g_pixel_trace.h, g_pixel_trace.hashes.size());
            for (size_t i = 0; i < g_pixel_trace.hashes.size(); ++i) {
                out << fmt::format("{} vs {:#x} ps {:#x}\n", i, g_pixel_trace.hashes[i].first,
                                   g_pixel_trace.hashes[i].second);
            }
        }
        if (std::FILE* file = std::fopen((dir / "pixel-trace.bin").string().c_str(), "wb")) {
            std::fwrite(g_pixel_trace.buffer->Mapped(), 1, stride * g_pixel_trace.hashes.size(), file);
            std::fclose(file);
        }
        g_pixel_trace.hashes.clear();
    } else if (!g_pixel_trace.hashes.empty()) {
        std::ofstream out{dir / "pixel-trace.txt"};
        const auto* words = reinterpret_cast<const u32*>(g_pixel_trace.buffer->Mapped());
        for (size_t i = 0; i < g_pixel_trace.hashes.size(); ++i) {
            out << fmt::format("{} vs {:#x} ps {:#x}", i, g_pixel_trace.hashes[i].first,
                               g_pixel_trace.hashes[i].second);
            for (size_t p = 0; p < TracedPixels.size(); ++p) {
                out << fmt::format(" {:08x}", words[i * TracedPixels.size() + p]);
            }
            out << "\n";
        }
        g_pixel_trace.hashes.clear();
    }
#endif
    for (const auto& snap : pass_snaps) { // DIAG-226
        if (std::FILE* file = std::fopen((dir / snap.name).string().c_str(), "wb")) {
            std::fwrite(snap.buffer->Mapped(), 1, snap.buffer->Size(), file);
            std::fclose(file);
        }
    }
    if (!pass_snaps.empty()) {
        LOG_WARNING(Render_Vulkan, "DIAG-226: {} pass snapshots dumped", pass_snaps.size());
    }
    pass_snaps.clear();
    last_snap_key = {};
    pass_snap_index = 0;
    LOG_WARNING(Render_Vulkan, "NAT-116: {} render targets and textures of the frame dumped to {}",
                written_images, dir.string());
    if(scene_indirect_buffer){
        scene_indirect_buffer->Invalidate();
        if(auto* f=std::fopen((dir/"indirect-arguments.csv").string().c_str(),"w")){
            std::fputs("id,guest_address,guest_offset,x,y,z\n",f);
            for(size_t i=0;i<scene_indirect_args.size();++i){const auto& arg=scene_indirect_args[i];std::array<u32,3> xyz{};std::memcpy(xyz.data(),scene_indirect_buffer->Mapped()+i*16,12);std::fprintf(f,"%llu,0x%llx,%llu,%u,%u,%u\n",arg.id,arg.address,arg.offset,xyz[0],xyz[1],xyz[2]);}std::fclose(f);
        }
    }
    scene_indirect_buffer.reset();scene_indirect_args.clear();
    SceneTrace::Save(dir,r.instance.GetDevice());
    dump_entries.clear();
    dump_textures.clear();
#endif
}

u32* DiagLdsReadCounters(); // vk_pipeline_cache.cpp

// DIAG-SGT-023 (SHADGT_DIAG_ORDERED_FRACTION=1): every 5 s, the recorder's time per presented
// frame split into what a two-thread recorder could run on both threads (parallel), what must
// take turns in draw order (ordered), what needs both threads drained (barrier) and what could go
// either way with more work (uncertain), with the sites that took the most.
static void ReportOrderedFraction(u64 frame) {
    namespace OT = Native::OrderedTiming;
    if (!OT::Enabled()) {
        return;
    }
    using clock = std::chrono::steady_clock;
    static thread_local bool started = false;
    static thread_local u64 last_frame = 0;
    static thread_local u64 last_ticks = 0;
    static thread_local clock::time_point last_time{};
    const auto now = clock::now();
    if (!started) {
        started = true;
        last_frame = frame;
        last_ticks = OT::Ticks();
        last_time = now;
        OT::Local() = {};
        return;
    }
    if (now - last_time < std::chrono::seconds{5}) {
        return;
    }
    const u64 ticks = OT::Ticks();
    const double ns_per_tick =
        double(std::chrono::duration_cast<std::chrono::nanoseconds>(now - last_time).count()) /
        double(std::max<u64>(1, ticks - last_ticks));
    const double frames = double(std::max<u64>(1, frame - last_frame));
    OT::Totals& t = OT::Local();
    const auto ms = [&](u64 value) { return double(value) * ns_per_tick / 1e6 / frames; };
    const u64 parallel = t.kind[size_t(OT::Kind::Parallel)];
    const u64 uncertain = t.kind[size_t(OT::Kind::Uncertain)];
    const u64 ordered = t.kind[size_t(OT::Kind::Ordered)];
    const u64 barrier = t.kind[size_t(OT::Kind::Barrier)];
    const u64 resolve = t.kind[size_t(OT::Kind::Resolve)];
    const u64 encode = t.kind[size_t(OT::Kind::Encode)];
    const double all =
        double(std::max<u64>(1, parallel + uncertain + ordered + barrier + resolve + encode));
    std::array<u32, OT::SiteCount> order{};
    std::iota(order.begin(), order.end(), 0u);
    std::ranges::sort(order, [&](u32 a, u32 b) { return t.site[a] > t.site[b]; });
    std::string top;
    for (const u32 site : order) {
        if (t.site[site] == 0) {
            break;
        }
        if (site == OT::DrawTotal || site == OT::DispatchTotal) {
            continue;
        }
        top += fmt::format(" {} {:.2f} ms {:.0f}x;", OT::kName[site], ms(t.site[site]),
                           double(t.calls[site]) / frames);
    }
    LOG_INFO(Render_Vulkan,
             "DIAG-SGT-023: {:.0f} frames, {:.0f} draws and {:.0f} dispatches a frame; recorder ms a "
             "frame {:.2f} = parallel {:.2f} + uncertain {:.2f} + ordered {:.2f} + barrier {:.2f} + "
             "binding phase {:.2f} + encode phase {:.2f}; "
             "ordered {:.1f}%, ordered and barrier {:.1f}%, with uncertain {:.1f}%; draw and "
             "dispatch time outside tagged sites {:.2f} ms; tagged sites (a frame, largest first):{}",
             frames, double(t.draws) / frames, double(t.dispatches) / frames,
             ms(parallel + uncertain + ordered + barrier + resolve + encode), ms(parallel),
             ms(uncertain), ms(ordered), ms(barrier), ms(resolve), ms(encode),
             100.0 * double(ordered) / all,
             100.0 * double(ordered + barrier) / all,
             100.0 * double(ordered + barrier + uncertain) / all, ms(parallel), top);
    // The same time if the binding phase is resolved in draw order into a per-draw record (the
    // recorders then encode from it): its own time is ordered as well.
    OT::EndRun(t);
    std::string runs;
    for (size_t bucket = 0; bucket < t.runs.size(); ++bucket) {
        const u64 low = u64{1} << bucket;
        const std::string length = bucket == 7   ? fmt::format("{}+", low)
                                   : bucket == 0 ? std::string{"1"}
                                                 : fmt::format("{}-{}", low, 2 * low - 1);
        runs += fmt::format(" {}: {:.1f} ({:.1f}% of draws);", length,
                            double(t.runs[bucket]) / frames,
                            100.0 * double(t.run_draws[bucket]) /
                                double(std::max<u64>(1, t.resolved)));
    }
    LOG_INFO(Render_Vulkan,
             "DIAG-SGT-023 resolve: binding phase {:.2f} ms a frame of its own; resolved ahead, "
             "ordered and barrier {:.1f}%, with uncertain {:.1f}% (parallel left {:.2f} ms); {:.0f} "
             "draws and dispatches a frame resolved, {:.1f}% of them recorded resource work at their "
             "place; runs without (a frame, by length):{}",
             ms(resolve), 100.0 * double(ordered + barrier + resolve) / all,
             100.0 * double(ordered + barrier + resolve + uncertain) / all, ms(parallel),
             double(t.resolved) / frames,
             100.0 * double(t.resolve_recorded) / double(std::max<u64>(1, t.resolved)), runs);
    auto lines = t.splice_lines;
    std::ranges::sort(lines, [](const auto& a, const auto& b) { return a.second > b.second; });
    std::string splices;
    for (const auto& [line, count] : lines) {
        if (count != 0) {
            splices += fmt::format(" {} {:.1f};", line, double(count) / frames);
        }
    }
    LOG_INFO(Render_Vulkan, "DIAG-SGT-023 splices a frame by calling line (vk_rasterizer_native.cpp):{}",
             splices);
    // A resolve thread feeding an encode thread: the encode side is the encode phase's own time;
    // everything else stays on the resolve side (with the recorder's time outside any draw).
    LOG_INFO(Render_Vulkan,
             "DIAG-SGT-023 pipeline: encode side {:.2f} ms a frame ({:.1f}% of scoped recorder "
             "time), resolve side {:.2f} ms",
             ms(encode), 100.0 * double(encode) / all,
             ms(parallel + uncertain + ordered + barrier + resolve));
    const auto per_frame = [&](u64 n) { return double(n) / frames; };
    if (t.binder[OT::BinderJobs] + t.binder[OT::BinderInline] != 0) {
        LOG_INFO(Render_Vulkan,
                 "DIAG-SGT-023 binder a frame (FEAT-SGT-022): {:.0f} jobs, {:.0f} binds made on the "
                 "recorder, {:.0f} drains; the recorder waited {:.2f} ms",
                 per_frame(t.binder[OT::BinderJobs]), per_frame(t.binder[OT::BinderInline]),
                 per_frame(t.binder[OT::BinderDrains]), ms(t.binder[OT::BinderWaitTicks]));
    }
    LOG_INFO(Render_Vulkan,
             "DIAG-SGT-023 prepared draws a frame (OPT-010): found {:.1f}, none {:.1f}, used {:.1f}, "
             "rejected for pipeline {:.1f}, user data {:.1f}, unmap {:.1f}, images {:.1f}, buffers "
             "{:.1f}, dropped after the vertices {:.1f}",
             per_frame(t.prepared[0]), per_frame(t.prepared[1]), per_frame(t.prepared[7]),
             per_frame(t.prepared[2]), per_frame(t.prepared[3]), per_frame(t.prepared[4]),
             per_frame(t.prepared[5]), per_frame(t.prepared[6]), per_frame(t.prepared[8]));
    t = {};
    last_frame = frame;
    last_ticks = ticks;
    last_time = now;
}

void NativeRenderer::Report() {
    ReportOrderedFraction(frame); // DIAG-SGT-023
    // PERF-SGT-337: everything below is due every 10 s; one draw in a stride looks at the clock.
    // FEAT-SGT-079 (free21): with FREE_DEPTH=2 each recorder counts its own stride, and a draw without `mutex`
    // takes it once its report is due (what follows is `mutex`'s).
    static thread_local Native::PollStride t_report_poll{Native::ClockPollDraws()};
    if (!(Native::LockTime::FreeDepth() >= 2 ? t_report_poll : report_poll).Due()) {
        return;
    }
    Native::LockTime::FreeTakeAt(Native::LockTime::PointReport);
    if (versions_mode != 0) {
        ReportVersions(); // FEAT-SGT-079
    }
    if (u32* counters = DiagLdsReadCounters()) {
        // DIAG-GTS-459: every 10 s, each hull shader slot's emulated LDS reads and how many of
        // them read past the patch's own control points (the writer pass serves only those).
        static auto last = std::chrono::steady_clock::now();
        const auto at = std::chrono::steady_clock::now();
        if (at - last >= std::chrono::seconds{10}) {
            last = at;
            std::string text;
            for (u32 slot = 0; slot < 64; ++slot) {
                const u32 reads = counters[slot * 2];
                const u32 outside = counters[slot * 2 + 1];
                if (reads != 0) {
                    text += fmt::format(" slot {}: {} reads, {} outside the patch;", slot, reads,
                                        outside);
                }
                counters[slot * 2] = 0;
                counters[slot * 2 + 1] = 0;
            }
            LOG_WARNING(Render_Vulkan, "DIAG-GTS-459 hull LDS reads (10 s):{}",
                        text.empty() ? std::string{" none"} : text);
        }
    }
    static std::chrono::steady_clock::time_point sampler_last{};
    if (std::chrono::steady_clock::now() - sampler_last >= std::chrono::seconds{10}) {
        // FIX-GTS-503: dropped samplers the GPU is done with go; the counts when they moved (every
        // 10 s, in every build).
        sampler_last = std::chrono::steady_clock::now();
        std::scoped_lock lock{sampler_mutex};
        DestroyRetiredSamplers();
        const std::array<u64, 4> counts{samplers_made,
                                        samplers_dropped.load(std::memory_order_relaxed),
                                        sampler_stand_ins,
                                        samplers_refused.load(std::memory_order_relaxed)};
        if (counts != sampler_report) {
            LOG_INFO(Render_Vulkan,
                     "FIX-GTS-503: {} samplers ({} more waiting for the GPU), limit {}; in all {} "
                     "made, {} dropped, {} lookups served by a stand-in, {} lookups of an S# with "
                     "reserved bits got the default sampler",
                     samplers.size(), retired_samplers.size(), SamplerLimit(), counts[0],
                     counts[1], counts[2], counts[3]);
            sampler_report = counts;
        }
    }
    static std::chrono::steady_clock::time_point users_last{};
    if (std::chrono::steady_clock::now() - users_last >= std::chrono::seconds{10}) {
        // FIX-SGT-044: the kept sets' handle lists, when a list was thinned (every build). Not
        // under sampler_mutex: StoreLongSet takes that one inside long_sets_mutex.
        users_last = std::chrono::steady_clock::now();
        std::scoped_lock long_lock{long_sets_mutex};
        Native::LockTime::LeafHold leaf_hold_879{Native::LockTime::LeafLongSets}; // FEAT-SGT-079 (free26)
        const auto thinned = long_sets.users.TakeStats();
        if (thinned.passes != 0) {
            LOG_INFO(Render_Vulkan,
                     "FIX-SGT-044 (10 s): kept sets' handle lists thinned {} times, {} entries "
                     "looked at, {} stale ones removed, longest list {}; {} sets kept",
                     thinned.passes, thinned.scanned, thinned.removed, thinned.longest,
                     long_sets.users.Kept());
        }
    }
#if !defined(NDEBUG)
    const auto now = std::chrono::steady_clock::now();
    if (now - last_report < std::chrono::seconds{10}) {
        return;
    }
    const double seconds = std::chrono::duration<double>(now - last_report).count();
    last_report = now;
    // DIAG-GT7-005: the recorder's time in the window by part, in ms a second.
    const std::string recorder_parts = [&] {
        if (!AmdGpu::RecorderParts::On()) {
            return std::string{};
        }
        const auto ns = AmdGpu::RecorderParts::Take();
        u64 busy = 0;
        std::string text;
        for (u32 i = 0; i < ns.size(); ++i) {
            busy += ns[i];
            text += fmt::format("{}{:.1f}", i == 0 ? "" : "/", ns[i] / 1e6 / seconds);
        }
        return fmt::format("jobs/draw jobs/draws/dispatches/labels/DMAs/splices/submits/uploads/"
                           "write-backs/GPU waits/lists ahead {}, busy {:.1f}",
                           text, busy / 1e6 / seconds);
    }();
    if (!recorder_parts.empty()) {
        LOG_INFO(Render_Vulkan, "DIAG-GT7-005 (10 s): recorder ms a second in {}", recorder_parts);
    }
    const auto& registry_stats = registry->GetStats();
    const u64 uploads = registry_stats.uploads.load();
    const u64 upload_bytes = registry_stats.upload_bytes.load();
    const u64 evicted = registry_stats.evicted.load();
    std::array<u64, 3> stale{};
    for (u32 i = 0; i < stale.size(); ++i) {
        stale[i] = registry_stats.stale[i].load();
    }
    // The textures uploaded most in the window.
    std::vector<std::tuple<u32, VAddr, u32, u32, u64, bool>> busy;
    registry->ForEachOverlapping(0, ~VAddr{0}, [&](Native::ImageEntry& entry) {
        if (const u32 count = entry.upload_count.exchange(0); count >= 4) {
            busy.emplace_back(count, entry.info.guest_address, entry.info.size.width,
                              entry.info.size.height, entry.info.guest_size, entry.from_cpu);
        }
    });
    std::ranges::sort(busy, std::greater{});
    std::string busiest;
    for (size_t i = 0; i < std::min<size_t>(busy.size(), 5); ++i) {
        const auto& [count, address, width, height, size, texture] = busy[i];
        busiest += fmt::format(" {} {:#x} {}x{} ({} KB) x{};", texture ? "texture" : "target",
                               address, width, height, size / 1024, count);
    }
    std::string crowded;
    for (const auto& [address, count] : registry->Crowded(4)) {
        crowded += fmt::format(" {:#x} x{};", address, count);
        if (crowded.size() < 40) {
            // PERF-GT7-011: what the busiest address holds (textures, of them idle and made of
            // targets).
            u32 textures = 0, idle = 0, made_of_targets = 0;
            registry->ForEachOverlapping(address, address + 1, [&](Native::ImageEntry& entry) {
                if (entry.info.guest_address != address || !entry.from_cpu) {
                    return;
                }
                ++textures;
                idle += entry.last_use.load(std::memory_order_relaxed) + 120 < frame ? 1 : 0;
                std::scoped_lock lock{entry.sources_mutex};
                made_of_targets += entry.sources.empty() ? 0 : 1;
            });
            crowded.pop_back();
            crowded += fmt::format(" ({} textures, {} idle, {} made of targets);", textures, idle,
                                   made_of_targets);
        }
    }
    LOG_INFO(Render_Vulkan,
             "NAT-108 images (10 s): {} uploads ({:.1f} MB), {} skipped as unchanged (NAT-109), "
             "textures made stale by CPU writes {}, unmaps {}, GPU writes {} ({} targets so far, "
             "NAT-119); {} targets parts of others so far (FIX-197); {} evicted, {} live, most at "
             "one address:{}; uploaded most:{}",
             uploads - report_base.uploads, (upload_bytes - report_base.upload_bytes) / 1048576.0,
             registry->GetUploadStats().unchanged.exchange(0),
             stale[0] - report_base.stale[0], stale[1] - report_base.stale[1],
             stale[2] - report_base.stale[2], registry_stats.targets_rewritten.load(),
             registry_stats.target_parts.load(), evicted - report_base.evicted, registry->Count(),
             crowded,
             busiest.empty() ? std::string{" none"} : busiest);
    report_base = {uploads, upload_bytes, evicted, stale};
    size_t dynamic_count;
    {
        std::scoped_lock books{write_books_mutex}; // FEAT-SGT-079
        dynamic_count = dynamic_granules.size();
    }
    LOG_INFO(Render_Vulkan,
             "NAT-100 native (10 s): {} draws, {} dispatches, {} skipped, {} without pipeline, "
             "{} indirect draws ({} not drawn, NAT-161); "
             "{} passes, {} barriers ({} pass barriers, {} passes unblocked, NAT-140), {} lists "
             "run; {} reads copied ({:.1f} MB), {} ranges bound "
             "empty, {} images bound empty; {} fills, {} copies, {} meta clears, {} inline "
             "writes, {} pictures copied from targets, {} written back, {} CPU writes to textures, "
             "{} ranges gathered, region binds/made/refreshes {}/{}/{} (NAT-114; {} regions, "
             "{:.1f} MB, {} pages refreshed in {:.1f} ms; {} guest buffers in {:.1f} ms), "
             "mirrors {} ({:.1f} MB; NAT-150: {} binds, {} made ({:.1f} MB), {} dropped as "
             "CPU-written, {} evicted, {} over budget, {} pages refreshed, {} granules read in "
             "place), "
             "memo hits textures {}/{} buffers {} (OPT-002/003), vertex ranges in the "
             "previous one's mirror {} (OPT-004), vertex records skipped {} (OPT-005), "
             "prepared draws (OPT-010): {} used, {} without one, rejected (pipeline/user "
             "data/unmap/images/buffers) {}, made on job threads {} ({:.2f} us each, {} could "
             "not, {} replaced, {} stale), vertices from them {} ({} not), pipelines from "
             "them {} (OPT-012), record parts "
             "barrier/begin/dynamic/vertex/pipeline/bindings/draw/notes {}, "
             "fill shaders {}, targets rewritten by clears/uploads/partial clears/fills "
             "{}/{}/{}/{} (NAT-120/124/132), "
             "on the GPU ({:.1f} MB), uploads from guest memory on the GPU/CPU {}/{}; images so far: "
             "{} lookups, {} textures and {} targets made, {} uploads ({:.1f} MB); {:.0f} draws/s, "
             "{:.2f} us a draw, {:.2f} us a dispatch on the recorder; images bound empty by "
             "reason (none/unmapped/format/geometry/outside/FIX-081/no image/nothing to read) {}; "
             "us per draw in "
             "pipeline/targets/buffers/textures(sources)/vertices/prepare/record {}",
             stats.draws, stats.dispatches, stats.skipped, stats.no_pipeline,
             stats.indirect_draws, stats.indirect_skipped, stats.passes,
             stats.barriers, stats.pass_barriers, stats.passes_unblocked, stats.splices,
             stats.copied_reads, stats.copied_bytes / 1048576.0,
             stats.unbound, stats.null_images, stats.fills, stats.copies, stats.meta_clears,
             stats.inline_writes, stats.source_copies, stats.writebacks,
             stats.cpu_writes.exchange(0),
             stats.gathers, stats.region_binds, stats.regions_made, stats.region_refreshes,
             regions.size(),
             [&] {
                 u64 bytes = 0;
                 for (const auto& [base, region] : regions) {
                     bytes += region.end - region.begin;
                 }
                 return bytes / 1048576.0;
             }(),
             stats.region_refresh_pages, stats.region_refresh_ns / 1e6, stats.guest_buffer_calls,
             stats.guest_buffer_ns * 16 / 1e6, // OPT-001: timed on one draw in 16
             mirrors.size(), mirror_bytes / 1048576.0,
             stats.mirror_binds, stats.mirrors_made, stats.mirror_made_bytes / 1048576.0,
             stats.mirrors_dropped, stats.mirrors_evicted, stats.mirror_over_budget,
             stats.mirror_refresh_pages, dynamic_count, stats.texture_memo_hits,
             stats.texture_lookups, stats.buffer_memo_hits, stats.vertex_near,
             stats.vertex_skipped, stats.prepared_used, stats.prepared_missing,
             fmt::join(stats.prepared_rejected, "/"), prepare_stats.made.load(),
             prepare_stats.made.load() ? prepare_stats.ns.load() / 1000.0 / prepare_stats.made.load()
                                       : 0.0,
             prepare_stats.failed.load(), prepare_stats.replaced.load(),
             prepare_stats.stale.load(), stats.prepared_vertices,
             stats.prepared_vertices_rejected, stats.prepared_installed,
             [&] {
                 std::string text;
                 for (u32 i = 0; i < stats.record_ns.size(); ++i) {
                     text += fmt::format("{}{:.2f}", i == 0 ? "" : "/",
                                         stats.timed_draws
                                             ? stats.record_ns[i] / 1000.0 / stats.timed_draws
                                             : 0.0);
                 }
                 return text;
             }(),
             stats.fill_shaders, stats.rewrite_clears, stats.rewrite_uploads,
             stats.rewrite_partial, stats.rewrite_fills,
             stats.gathered_bytes / 1048576.0,
             registry->GetUploadStats().gpu.load(), registry->GetUploadStats().cpu.load(),
             registry_stats.lookups.load(),
             registry_stats.created_textures.load(), registry_stats.created_targets.load(),
             registry_stats.uploads.load(), registry_stats.upload_bytes.load() / 1048576.0,
             stats.draws / seconds, stats.draws ? stats.draw_ns / 1000.0 / stats.draws : 0.0,
             stats.dispatches ? stats.dispatch_ns / 1000.0 / stats.dispatches : 0.0,
             fmt::join(stats.null_reasons, "/"), [&] {
                 std::string text;
                 for (u32 i = 0; i < stats.phase_ns.size(); ++i) {
                     text += fmt::format(
                         "{}{:.2f}", i == 0 ? "" : (i == 4 ? "(" : (i == 5 ? ")/" : "/")),
                         stats.timed_draws ? stats.phase_ns[i] / 1000.0 / stats.timed_draws
                                           : 0.0);
                 }
                 return text;
             }());
    if(stats.mirror_cross_address_reuses)
        LOG_INFO(Render_Vulkan,"NATIVE-MIRROR-REUSE copied_cross_address={} (complete destination copy recorded)",stats.mirror_cross_address_reuses);
    if(MirrorDiagnosticEnabled()) {
        const auto& d=mirror_diagnostic;
        LOG_INFO(Render_Vulkan,"NATIVE-MIRROR-DIAG candidate_new_same_dynamic_queued_promotion_region_dynamic_budget_source_not_called_acquire_queued_busy_or_stopping_occupied_ready_reused_discard_size_generation_cpu_drop_unmap_drop_success_capacity_nodirect_invalid={} examples={} (unknown=0xffffffffffffffff; promotion original ranges are not retained; unmap examples use pre-unmap generation; examples capped at 16, one per reason)",fmt::join(d.counts,"/"),d.example_count);
        LOG_INFO(Render_Vulkan,"NATIVE-MIRROR-SOURCE-PROBE missing_busy_invalid={} warm_attempts={} warm_queued={} (probe outcomes; original source_not_called includes later copy recheck failures)", fmt::join(d.source_outcomes,"/"), d.warm_attempts, d.warm_queued);
        for(u32 i=0;i<d.example_count;++i) {const auto& e=d.examples[i];
            int outside_current_request=-1;
            if(e.reason==MirrorCandidateDynamic && e.granule!=~u64{0} && e.requested_end>=e.requested_begin)
                outside_current_request=(e.granule>=e.requested_end || (e.granule<=e.requested_begin && e.requested_begin-e.granule>=65536));
            LOG_INFO(Render_Vulkan,"NATIVE-MIRROR-EXAMPLE reason={} requested_begin={:#x} requested_end={:#x} expanded_begin={:#x} expanded_end={:#x} generation={} blocked_granule={:#x} blocked_age_frames={} outside_current_request={} (-1 unknown)",e.reason,e.requested_begin,e.requested_end,e.expanded_begin,e.expanded_end,e.generation,e.granule,e.age,outside_current_request);
        }
        mirror_diagnostic={};
    }
    if (in_place.frames != 0) {
        const auto mb = [&](u32 i) { return in_place.total[i] * 64.0 / 1024.0 / in_place.frames; };
        LOG_INFO(Render_Vulkan,
                 "NAT-142: guest memory used in place per frame (64 KB pages, MB): vertices "
                 "{:.1f}, indices {:.1f}, read-only storage {:.1f}, storage read {:.1f}, storage "
                 "written {:.1f}; from video memory instead: mirrors {:.1f}, regions {:.1f} "
                 "(NAT-150; {} frames sampled)",
                 mb(0), mb(1), mb(2), mb(3), mb(4), mb(5), mb(6), in_place.frames);
        in_place.total = {};
        in_place.frames = 0;
    }
    LOG_INFO(Render_Vulkan,
        "OPT-PIPELINE-BINDS: graphics emitted={} reused={}, compute emitted={} reused={} in 10 s",
        Ctx().stream.pipelines.emitted[0], Ctx().stream.pipelines.reused[0],
        Ctx().stream.pipelines.emitted[1], Ctx().stream.pipelines.reused[1]);
    Ctx().stream.pipelines.ResetCounts();
    LOG_INFO(Render_Vulkan, "OPT-DESCRIPTORS: {} identical sets reused, {} sets allocated in 10 s",
             stats.descriptor_reuses, stats.descriptor_allocations);
    {
        std::scoped_lock lock{chunk_mutex};
        u64 upload_free_bytes = 0;
        for (const auto& chunk : free_chunks) upload_free_bytes += chunk.buffer->Size();
        LOG_INFO(Render_Vulkan,
                 "VRAM-OWNERS: native descriptor_pools active={} free={} retiring={} "
                 "upload_chunks active={} free={} retiring={} images_live={} images_evicted={} "
                 "views_retiring={} upload_free_bytes={}",
                 Ctx().stream.pools.size(), free_pools.size(), retiring_pools.size(),
                 Ctx().stream.chunks.size(), free_chunks.size(), retiring_chunks.size(),
                 registry->Count(), registry_stats.evicted.load(), retired_views.size(), upload_free_bytes);
    }
    LOG_INFO(Render_Vulkan, "NAT: flat uploads reused={} uploaded={} bytes_saved={} bytes_hashed={} reference_bytes_copied={} upload_bytes={} reuse_enabled={} retained_reference_bytes={}",
             stats.flat_upload_hits, stats.flat_upload_misses, stats.flat_upload_bytes_saved,
             stats.flat_upload_bytes_hashed, stats.flat_upload_reference_bytes, stats.flat_upload_bytes_uploaded,
             FlatUploadReuseEnabled(), UploadMemoFor(this).RetainedBytes());
    stats.flat_upload_hits = stats.flat_upload_misses = stats.flat_upload_bytes_saved = 0;
    stats.flat_upload_bytes_hashed = stats.flat_upload_reference_bytes = stats.flat_upload_bytes_uploaded = 0;
    if (ParallelEligibilityEnabled() && parallel_eligibility_owner==this) {
        auto& probe=parallel_eligibility_stats; probe.Flush();
        LOG_INFO(Render_Vulkan, "PARALLEL-ELIGIBILITY-DIAG observed={} upper_bound={} run_counts_1_2_4_8_16_32_64plus={}/{}/{}/{}/{}/{}/{} draws_per_bucket={}/{}/{}/{}/{}/{}/{}; not proof of safe worker recording",
            probe.observed,probe.eligible,probe.runs[0],probe.runs[1],probe.runs[2],probe.runs[3],probe.runs[4],probe.runs[5],probe.runs[6],
            probe.eligible_draws_in_runs[0],probe.eligible_draws_in_runs[1],probe.eligible_draws_in_runs[2],probe.eligible_draws_in_runs[3],probe.eligible_draws_in_runs[4],probe.eligible_draws_in_runs[5],probe.eligible_draws_in_runs[6]);
        LOG_INFO(Render_Vulkan,"PARALLEL-ELIGIBILITY-DIAG independent_filters race={} nonindexed={} single_color={} no_clear={} no_depth={} no_descriptors={} no_storage={} no_feedback={}",
            probe.race,probe.nonindexed,probe.single_color,probe.no_clear,probe.no_depth,probe.no_descriptors,probe.no_storage,probe.no_feedback);
        probe={};
    }
    if(auto* sidecar=FindParallelRuntime(this)) {
        for(u32 mode=0;mode<sidecar->record_partition.size();++mode) {
            const auto& p=sidecar->record_partition[mode];
            LOG_INFO(Render_Vulkan,"PARALLEL-RECORD-PARTITION mode_at_entry={} nominal_sample_rate=1/16 admission_samples={} admission_ns={} tail_samples={} tail_ns={} chunk_samples={} chunk_ns={} report_samples={} report_ns={} end_calls={} end_ns={} (end is inclusive and overlaps other scopes; chunk may include Splice/Drain; report sample completes after this log)",mode,p[0].count,p[0].wall_ns,p[1].count,p[1].wall_ns,p[2].count,p[2].wall_ns,p[3].count,p[3].wall_ns,p[4].count,p[4].wall_ns);
        }
        sidecar->record_partition={};
        LOG_INFO(Render_Vulkan,"PARALLEL-PRODUCER-CPU cumulative structure={} vertex={} snapshot={} actions={} upload_lookups={} stage_schemas={} stage_lookups={} clip_fast={} direct_table_cache_hits={}",sidecar->producer_structure_hits,sidecar->producer_vertex_hits,sidecar->producer_snapshot_hits,sidecar->producer_action_hits,sidecar->producer_upload_lookup_hits,sidecar->producer_stage_schema_hits,sidecar->producer_stage_lookup_hits,sidecar->clip_fast_hits,sidecar->direct_table_cache_hits);
        const auto& batch=sidecar->descriptor_updates;
        LOG_INFO(Render_Vulkan,"PARALLEL-DESCRIPTOR-BATCH cumulative logical_draws={} actual_calls={} staged_rows={} immediate_draws={} overflow_draws={} unsupported_draws={} high_rows={} pending_rows={} flush_end={} flush_serial={} flush_abandoned={} flush_capacity={} flush_unsupported={} flush_exception={}",
            batch.logical_draws,batch.actual_calls,batch.staged_rows,batch.immediate_draws,batch.overflow_draws,batch.unsupported_draws,batch.high_rows,batch.nw,batch.flushes[PendingDescriptorUpdates::EndPass],batch.flushes[PendingDescriptorUpdates::Serial],batch.flushes[PendingDescriptorUpdates::Abandoned],batch.flushes[PendingDescriptorUpdates::Capacity],batch.flushes[PendingDescriptorUpdates::Unsupported],batch.flushes[PendingDescriptorUpdates::Exception]);
        sidecar->FinishSerialEligibleRun();
        LOG_INFO(Render_Vulkan,"PARALLEL-SERIAL-ELIGIBLE runs_1={} runs_2_3={} runs_4_7={} runs_8plus={} max={} (serial bypass excludes unexamined draws; report boundaries split runs)",
            sidecar->serial_eligible_runs[0],sidecar->serial_eligible_runs[1],sidecar->serial_eligible_runs[2],sidecar->serial_eligible_runs[3],sidecar->serial_eligible_run_max);
        sidecar->serial_eligible_runs={};sidecar->serial_eligible_run_max=0;
        if(sidecar->whole_samples) {
            LOG_INFO(Render_Vulkan,"PARALLEL-WHOLE-PREFLIGHT sampled={} wall_ns={} max_ns={} cpu_samples={} cpu_100ns={} (1/128, enabled mode only)",
                sidecar->whole_samples,sidecar->whole_wall_ns,sidecar->whole_max_ns,sidecar->whole_cpu_samples,sidecar->whole_cpu_100ns);
            sidecar->whole_samples=sidecar->whole_wall_ns=sidecar->whole_max_ns=sidecar->whole_cpu_samples=sidecar->whole_cpu_100ns=0;
        }
        if(PreparedSampledProofRequested()) {
            LOG_INFO(Render_Vulkan,"PARALLEL-PREPARED-VIEW attempts={} accepted={} fallback={}",sidecar->prepared_view_attempts,sidecar->prepared_view_accepted,sidecar->prepared_view_fallbacks);
            sidecar->prepared_view_attempts=sidecar->prepared_view_accepted=sidecar->prepared_view_fallbacks=0;
            if(sidecar->prepared_proof_context){const auto state=sidecar->prepared_proof_context->state.load(std::memory_order_seq_cst);
                LOG_INFO(Render_Vulkan,"PARALLEL-PREPARED-VIEW-STATE mode={} generation={} active={}",bool(state&1),state>>1,sidecar->prepared_proof_context->active.load(std::memory_order_seq_cst));}
        }
        if(ParallelGateDiagEnabled()) {
#if !defined(NDEBUG)
            const auto streaming=sidecar->coordinator->TakeStreamStats();
            LOG_INFO(Render_Vulkan,"PARALLEL-DRAW-STREAM started={} published={} worker_started={} passes_with_early_work={} early_draws={} start_rejected={} (early work completed before stream seal)",
                streaming.started,streaming.published,streaming.worker_started,streaming.passes_with_early_work,streaming.early_draws,streaming.start_rejected);
#endif
            const auto top=sidecar->gates.Top();u64 shown=0;
            for(const auto& slot:top) if(slot.count) {shown+=slot.count;LOG_INFO(Render_Vulkan,"PARALLEL-GATE-DIAG mask={:#x} count={}",slot.mask,slot.count);}
            const auto& gates=sidecar->gates;
            LOG_INFO(Render_Vulkan,"PARALLEL-GATE-DIAG observed={} shown={} other={} overflow={} unstable={}",
                gates.observed,shown,gates.observed-shown-gates.overflow-gates.unstable,gates.overflow,gates.unstable);
            LOG_INFO(Render_Vulkan,"PARALLEL-GATE-LEGEND 0=race 1=shaderpatch 2=trace 3=native-view 4=alias 5=color-count 6=clear 7=depth 8=index-quad 9=composition 10=vertex-buffers 11=vertex-attributes 12=index-buffer 13=prepared-owner 14=stage-tess 15=attribute-known 16=resource-key-known 17=translation 18=fetch 19=direct-dma 20=fmask-storage-image 21=shader-clock 22=buffer-write 23=draw-write 24=descriptor-check 25=deep-unexamined 26=serial-scope-unexamined");
            LOG_INFO(Render_Vulkan,"PARALLEL-CAPTURED-VERTEX counts_0_1_2to3_4to7_8to15_16to31_32={}/{}/{}/{}/{}/{}/{} sum={} (captured draws only)",
                sidecar->captured_vertex_counts[0],sidecar->captured_vertex_counts[1],sidecar->captured_vertex_counts[2],sidecar->captured_vertex_counts[3],sidecar->captured_vertex_counts[4],sidecar->captured_vertex_counts[5],sidecar->captured_vertex_counts[6],sidecar->captured_vertex_sum);
            sidecar->captured_vertex_counts={};sidecar->captured_vertex_sum=0;
            const auto& vp=sidecar->view_proof_stats;
            LOG_INFO(Render_Vulkan,"PARALLEL-VIEW-PROOF queries={} first_hits={} index_hits={} walks={} fallbacks={} overflows={} wanted_builds={} wanted_overflows={} filtered_views={} (enabled proof only)",vp.queries,vp.first_hits,vp.index_hits,vp.walks,vp.fallbacks,vp.overflows,vp.wanted_builds,vp.wanted_overflows,vp.filtered_views);
            sidecar->view_proof_stats={};
            sidecar->gates={};
        }
        if(sidecar->ahead_context) {const auto& a=*sidecar->ahead_context;const auto batch=a.pools.GetStats();
            LOG_INFO(Render_Vulkan,"PARALLEL-PRODUCER-DESC mode={} preparing={} attempts={} ready={} used={} unused={} failures={} capacity={} allocation_calls={} allocated_sets={} spare_hits={} discarded_groups={} purged_spares={} used_sets={} unused_sets={} (cumulative; failures include busy/driver, capacity includes unsupported/cap)",
                a.mode.load(std::memory_order_acquire),a.active.load(std::memory_order_acquire),a.attempts.load(),a.ready.load(),a.used.load(),a.unused.load(),a.failures.load(),a.capacity.load(),batch.calls,batch.sets_allocated,batch.spare_hits,batch.discarded,batch.purged,a.used_sets.load(),a.unused_sets.load());}
        u64 sampler_entries=0;
        if(ParallelGateDiagEnabled()){std::scoped_lock sampler_lock{sampler_mutex};sampler_entries=samplers.size();}
        if(sidecar->view_sample.draws) {auto& v=sidecar->view_sample;const auto& q=v.proof;
            LOG_INFO(Render_Vulkan,"PARALLEL-VIEW-SAMPLE draws={} queried_draws={} image_infos={} sampled_entries={} queries={} first_hits={} index_hits={} walks={} fallbacks={} late_fallbacks={} overflows={} wanted_builds={} wanted_overflows={} filtered_views={} entries_0_1_2_4_8_16_32_64_128_129plus={}/{}/{}/{}/{}/{}/{}/{}/{}/{} (1/128 descriptor-safe draws; entry cardinality weighted by existing map lookups)",
                v.draws,v.queried_draws,v.image_infos,v.sampled_entries,q.queries,q.first_hits,q.index_hits,q.walks,q.fallbacks,q.fallbacks>=v.queried_draws?q.fallbacks-v.queried_draws:0,q.overflows,q.wanted_builds,q.wanted_overflows,q.filtered_views,
                v.cardinality[0],v.cardinality[1],v.cardinality[2],v.cardinality[3],v.cardinality[4],v.cardinality[5],v.cardinality[6],v.cardinality[7],v.cardinality[8],v.cardinality[9]);
            const auto sequence=v.sequence;v={};v.sequence=sequence;
        }
        static constexpr std::array whole_phase_names{"fast-screen","vertex","stage","attachments-alias-index","descriptor-schema-prefix","descriptor-row-final","push-snapshot","transition"};
        for(u32 i=0;i<sidecar->whole_phases.size();++i) {const auto& t=sidecar->whole_phases[i];
            if(t.count)LOG_INFO(Render_Vulkan,"PARALLEL-WHOLE-PHASE phase={} samples={} wall_ns={} wall_max_ns={} (1/128 considered; sequential slices nested in whole preflight, timer overhead included)",whole_phase_names[i],t.count,t.wall_ns,t.wall_max);
        }
        sidecar->whole_phases={};
        if(ParallelProofPhaseEnabled()) {
            LOG_INFO(Render_Vulkan,"PARALLEL-PROOF-PHASE-LEGEND 0=buffer-write-group 1=sampler-descriptor 2=sampled-view-descriptor 3=push-snapshot 4=upload-lookup 5=chunk-scan 6=direct-slot 7=readonly-slot 8=clip-slot; each subphase count is per invocation (including early clip probes), wall overlaps outer phases and includes timer overhead");
            for(u32 i=0;i<sidecar->proof_phases.size();++i) {const auto& t=sidecar->proof_phases[i];
                LOG_INFO(Render_Vulkan,"PARALLEL-PROOF-PHASE phase={} samples={} wall_ns={} wall_max_ns={}",i,t.count,t.wall_ns,t.wall_max);
            }
            sidecar->proof_phases={};
        }
        if(ParallelGateDiagEnabled()) {
            const auto timing=sidecar->coordinator->TakeCoordinatorTimingProbes();
            static constexpr std::array timing_names{"rotation","admission","queue-submit","drain","drain-wait","collect"};
static_assert(timing_names.size() == static_cast<std::size_t>(Native::Parallel::PassCoordinator::TimingPhase::Count), "timing_names size mismatch");
            for(std::size_t i=0;i<timing.phases.size();++i) {
                const auto& t=timing.phases[i];
                LOG_INFO(Render_Vulkan,"PARALLEL-COORD-TIMING phase={} count={} failed={} wall_ns={} window_s={:.3f} current_worker_mode={} (owner-thread; admission includes queue-submit; nested phases must not be added)",
                    timing_names[i],t.count,t.failed,t.ns,seconds,sidecar->applied_mode.Enabled());
            }
            const auto cost=Native::Parallel::TakeRecordingCostProbes();
            const u64 named=cost.validate_ns+cost.pipeline_bind_ns+cost.vertex_bind_ns+cost.descriptor_bind_ns+cost.draw_call_ns;
            const u64 residual=cost.total_pass_ns>named?cost.total_pass_ns-named:0;
            LOG_INFO(Render_Vulkan,"PARALLEL-RECORD-COST passes={} failed={} draws={} total_pass_ns_sum={} validate_ns={} pipeline_bind_ns={} vertex_bind_ns={} descriptor_bind_ns={} draw_call_ns={} residual_ns={} pipeline_changes={} vertex_changes={} set_bind_calls={} window_s={:.3f} (process-wide completed-pass wall sums; overlaps across threads; excludes merge lock; not critical-path or GPU time; clocks included)",
                cost.pass_count,cost.failure_count,cost.draw_count,cost.total_pass_ns,cost.validate_ns,cost.pipeline_bind_ns,cost.vertex_bind_ns,cost.descriptor_bind_ns,cost.draw_call_ns,residual,cost.pipeline_change_count,cost.vertex_change_count,cost.descriptor_flush_count,seconds);
        }
        const auto admission=sidecar->coordinator->TakeAdmissionDiag();
        const auto report_rejections=[&](const char* kind,const auto& v) {
            LOG_INFO(Render_Vulkan,"PARALLEL-ADMISSION-REJECT kind={} failed={} zero_epoch={} epoch_mismatch={} node_cap={} validation={} invalid={} overflow={} charge={} budget_count={} budget_bytes={}",kind,v[0],v[1],v[2],v[3],v[4],v[5],v[6],v[7],v[8],v[9]);
        };
        report_rejections("small",admission.small_rejected);report_rejections("large",admission.large_rejected);report_rejections("prefix",admission.prefix_rejected);
        LOG_INFO(Render_Vulkan,"PARALLEL-ADMISSION small_attempts={} small_accepted={} small_submit_failed={} small_exceptions={} large_attempts={} large_accepted={} large_submit_failed={} large_exceptions={} prefix_attempts={} prefix_accepted={} prefix_exceptions={} partial_drain={} partial_large={}",admission.small_attempts,admission.small_accepted,admission.small_submit_failed,sidecar->small_admission_exceptions,admission.large_attempts,admission.large_accepted,admission.large_submit_failed,sidecar->large_admission_exceptions,admission.prefix_attempts,admission.prefix_accepted,admission.prefix_exceptions,admission.partial_drain,admission.partial_large);
        const auto& budget=admission.budget;
        LOG_INFO(Render_Vulkan,"PARALLEL-BUDGET current_count={} current_bytes={} max_count={} max_bytes={} interval_peak_count={} interval_peak_bytes={}",budget.count,budget.bytes,budget.max_count,budget.max_bytes,budget.peak_count,budget.peak_bytes);
        const auto& rotation=sidecar->rotation_diag;const auto& sizes=sidecar->pass_size_hist;
        LOG_INFO(Render_Vulkan,"PARALLEL-ROTATION attempts={} success={} invalid={} preflight={} acquire={} command={} prefix={} exception={} pass_sizes_0_1_2_3_4_5_6_7_8plus={},{},{},{},{},{},{},{},{}",rotation.attempts,rotation.success,rotation.invalid,rotation.preflight,rotation.acquire,rotation.command,rotation.prefix,rotation.exception,sizes[0],sizes[1],sizes[2],sizes[3],sizes[4],sizes[5],sizes[6],sizes[7],sizes[8]);
        sidecar->rotation_diag={};sidecar->pass_size_hist={};sidecar->small_admission_exceptions=sidecar->large_admission_exceptions=0;
        const auto workers=sidecar->coordinator->TakeStats();
        if(sidecar->coordinator->TransferEnabled()) {const auto transfer=sidecar->coordinator->TakeTransferStats();
            LOG_INFO(Render_Vulkan,"PARALLEL-TRANSFER-PASSES attempts={} success={} fallback={}",transfer.success+transfer.fallback,transfer.success,transfer.fallback);}
        const auto groups=sidecar->coordinator->TakeGroupStats();
        LOG_INFO(Render_Vulkan,"PARALLEL-SERIAL-SPLIT attempts={} success={} first_draws={}",sidecar->serial_split_attempts,sidecar->serial_split_success,sidecar->serial_split_first_draws);
        sidecar->serial_split_attempts=sidecar->serial_split_success=sidecar->serial_split_first_draws=0;
        if(ParallelGateDiagEnabled()) for(unsigned reason=0;reason<3;++reason) {
            const auto& p=groups.passes[reason];const auto& d=groups.draws[reason];
            LOG_INFO(Render_Vulkan,"PARALLEL-BATCH-GROUP reason={} passes1to8={},{},{},{},{},{},{},{} draws1to8plus={},{},{},{},{},{},{},{} lead_samples={} lead_ns={} lead_max_ns={}",reason,p[1],p[2],p[3],p[4],p[5],p[6],p[7],p[8],d[1],d[2],d[3],d[4],d[5],d[6],d[7],d[8],groups.lead_samples,groups.lead_ns,groups.lead_max_ns);
        }
        {
            const auto& f=sidecar->descriptor_fail_reasons;
            LOG_INFO(Render_Vulkan,"PARALLEL-DESCRIPTOR-FAIL preloop={} pnext={} buffer_slice={} buffer_unproved={} image_slice={} sampler_invalid={} sampler_unknown={} image_invalid={} image_unknown={} snapshot={} batch_invalidated={} samples={}",
                f[0],f[1],f[2],f[3],f[4],f[5],f[6],f[7],f[8],f[9],f[10],sidecar->descriptor_samples);
            sidecar->descriptor_fail_reasons={};sidecar->descriptor_samples=0;
        }
        LOG_INFO(Render_Vulkan,"PARALLEL-BUFFER-PREFIX attempts={} accepted={} fallback={} coherence_miss={} invalidations={}",sidecar->buffer_prefix_attempts,sidecar->buffer_prefix_accepts,sidecar->buffer_prefix_fallbacks,sidecar->buffer_prefix_coherence_misses,sidecar->buffer_prefix_invalidations);
        sidecar->buffer_prefix_attempts=sidecar->buffer_prefix_accepts=sidecar->buffer_prefix_fallbacks=sidecar->buffer_prefix_coherence_misses=sidecar->buffer_prefix_invalidations=0;
        if(sidecar->native_upload_attempts)LOG_INFO(Render_Vulkan,"PARALLEL-NATIVE-UPLOAD attempts={} accepted={} fallback={} uploads_skipped={} (proof accepted after final validation, not queue admission)",sidecar->native_upload_attempts,sidecar->native_upload_accepts,sidecar->native_upload_fallbacks,sidecar->native_upload_skipped);
        sidecar->native_upload_attempts=sidecar->native_upload_accepts=sidecar->native_upload_fallbacks=sidecar->native_upload_skipped=0;
        if(sidecar->native_vi_attempts)LOG_INFO(Render_Vulkan,"PARALLEL-NATIVE-VI attempts={} accepted={} fallback={} vertex_bindings_skipped={} (proof accepted after final validation, not queue admission)",sidecar->native_vi_attempts,sidecar->native_vi_accepts,sidecar->native_vi_fallbacks,sidecar->native_vi_skipped);
        sidecar->native_vi_attempts=sidecar->native_vi_accepts=sidecar->native_vi_fallbacks=sidecar->native_vi_skipped=0;
        if(sidecar->image_bitmap_draws)LOG_INFO(Render_Vulkan,"PARALLEL-IMAGE-BITMAP draws={} sealed_rows={} (proof available before final validation)",sidecar->image_bitmap_draws,sidecar->image_bitmap_rows);
        sidecar->image_bitmap_draws=sidecar->image_bitmap_rows=0;
        LOG_INFO(Render_Vulkan,"PARALLEL-IMAGE-BATCH draws={} infos={} fallbacks={} invalidations={}",sidecar->image_batch_draws,sidecar->image_batch_infos,sidecar->image_batch_fallbacks,sidecar->image_batch_invalidations);
        sidecar->image_batch_draws=sidecar->image_batch_infos=sidecar->image_batch_fallbacks=sidecar->image_batch_invalidations=0;
        {
            const auto& f=sidecar->readonly_guard_failures;
            const auto& k=sidecar->readonly_special_kinds;
            LOG_INFO(Render_Vulkan,"PARALLEL-READONLY-GUARDS missing_stage={} special={} written={} zero_base={} zero_size={} size_ge_1g={} address_limit={} special_guest={} special_flatbuf={} special_pagetable={} special_fault={} special_gds={} special_shared={} special_clip={} special_direct_table={} special_other={}",
                f[0],f[1],f[2],f[3],f[4],f[5],f[6],k[0],k[1],k[2],k[3],k[4],k[5],k[6],k[7],k[8]);
            sidecar->readonly_guard_failures={};sidecar->readonly_special_kinds={};
        }
        LOG_INFO(Render_Vulkan,"PARALLEL-RECORD-DIAG absent_sampled_attempts={} absent_sampled_accepted={} absent_sampled_rejected={} sampled_null_view={} sampled_nonnull_sampler={} sampled_nongeneral={} sampled_canonical_null={} absent_mode0_attempts={} absent_mode0_accepted={} absent_mode0_rejected={} natural_preclosed={} natural_captured={} natural_serial_fallback={} natural_binding_skip={} sampler_entries={} sampler_proof_hits={} sampler_proof_misses={} sampler_scan_steps={} sampler_scan_positives={} proof_table_builds={} proof_table_hits={} extended_clear_rejected={} fast_rejected={} no_pass_room_rejected={} serial_scope_bypassed={} owner_slot_pressure={} eligible_in_serial_scope_examined={} eligible_in_active_scope={} eligible_at_boundary={} vertex_candidates={} vertex_preflight={} vertex_backing_pass={} vertex_bad_structure={} vertex_bad_binding={} vertex_bad_pnext={} vertex_unknown_backing={} vertex_direct_ranges={} vertex_direct_attempts={} vertex_direct_matches={} descriptor_readonly_attempts={} descriptor_readonly_regions={} descriptor_readonly_imports={} descriptor_readonly_uncontained={} descriptor_readonly_unmatched={} descriptor_clip_nulls={} direct_slot_attempts={} direct_slot_accepted={} considered={} eligible={} resource_key_unknown={} buffer_present={} alias_rejected={} descriptor_rejected={} missing_sets={} preflight_samples={} preflight_wall_ns={} preflight_cpu_samples={} preflight_cpu_100ns={} passes={} draws={} queued={} synchronous={} worker_jobs={} worker_wall_ns_sum={} worker_cpu_100ns={} worker_cpu_samples={} peak_workers={} worker_recorded_passes={} worker_recorded_draws={} small_groups_submitted={} small_groups_synchronous={} small_passes={} small_submitted_draws={} drain_wall_ns={} coordinator_cpu_100ns={} coordinator_cpu_samples={} pending={} inflight={}",
            sidecar->absent_sampled_attempts,sidecar->absent_sampled_accepted,sidecar->absent_sampled_rejected,sidecar->sampled_null_view,sidecar->sampled_nonnull_sampler,sidecar->sampled_nongeneral,sidecar->sampled_canonical_null,sidecar->absent_mode0_attempts,sidecar->absent_mode0_accepted,sidecar->absent_mode0_rejected,sidecar->natural_preclosed,sidecar->natural_captured,sidecar->natural_serial_fallback,sidecar->natural_binding_skip,sampler_entries,sidecar->sampler_proof_hits,sidecar->sampler_proof_misses,sidecar->sampler_scan_steps,sidecar->sampler_scan_positives,sidecar->proof_table_builds,sidecar->proof_table_hits,sidecar->extended_clear_rejected,sidecar->fast_rejected,sidecar->no_pass_room_rejected,sidecar->serial_scope_bypassed,sidecar->owner_slot_pressure,sidecar->eligible_in_serial_scope,sidecar->eligible_in_active_scope,sidecar->eligible_at_boundary,sidecar->vertex_candidates,sidecar->vertex_preflight_draws,sidecar->vertex_backing_pass,sidecar->vertex_bad_structure,sidecar->vertex_bad_binding,sidecar->vertex_bad_pnext,sidecar->vertex_unknown_backing,sidecar->vertex_direct_ranges,sidecar->vertex_direct_attempts,sidecar->vertex_direct_matches,sidecar->descriptor_readonly_attempts,sidecar->descriptor_readonly_regions,sidecar->descriptor_readonly_imports,sidecar->descriptor_readonly_uncontained,sidecar->descriptor_readonly_unmatched,sidecar->descriptor_clip_nulls,sidecar->direct_slot_attempts,sidecar->direct_slot_accepted,sidecar->considered,sidecar->eligible,sidecar->unknown_resource_key,sidecar->buffer_rejected,sidecar->alias_rejected,sidecar->descriptor_rejected,sidecar->missing_sets,sidecar->preflight_samples,sidecar->preflight_wall_ns,sidecar->preflight_cpu_samples,sidecar->preflight_cpu_100ns,sidecar->passes,sidecar->draws,sidecar->queued,sidecar->synchronous,workers.jobs,workers.wall_ns,workers.cpu_100ns,workers.cpu_samples,workers.peak,workers.recorded_passes,workers.recorded_draws,workers.small_groups_submitted,workers.small_groups_synchronous,workers.small_passes,workers.small_submitted_draws,sidecar->drain_ns,sidecar->coordinator_cpu_100ns,sidecar->coordinator_cpu_samples,
            sidecar->coordinator->PendingNodes(),sidecar->coordinator->InFlightNodes());
        if(sidecar->inline_continuations)LOG_INFO(Render_Vulkan,"PARALLEL-INLINE-CONTINUATION synchronous={}",sidecar->inline_continuations);
        sidecar->inline_continuations=0;
        constexpr std::array<const char*,3> closure_origins{"split","preclosed","other"};
        constexpr std::array<const char*,2> closure_outcomes{"queued","synchronous"};
        for(u32 origin=0;origin<3;++origin) {
            const auto& c=sidecar->pass_closure;
            for(u32 outcome=0;outcome<2;++outcome) {
                const auto& buckets=c.sizes[origin][outcome];
                if(std::ranges::any_of(buckets,[](u64 n){return n!=0;}))
                    LOG_INFO(Render_Vulkan,"PARALLEL-PASS-CLOSURE origin={} outcome={} sizes_0_1_2to3_4to7_8to31_32to255_256={} (queued means coordinator accepted)",closure_origins[origin],closure_outcomes[outcome],fmt::join(buckets,"/"));
            }
            const auto& reasons=c.reasons[origin];
            if(c.empty_aborts[origin] || std::ranges::any_of(reasons,[](u64 n){return n!=0;}))
                LOG_INFO(Render_Vulkan,"PARALLEL-PASS-REASONS origin={} other_fast_ineligible_notrendering_target_full_missing={} empty_aborts={} (first short-circuit reason)",closure_origins[origin],fmt::join(reasons,"/"),c.empty_aborts[origin]);
        }
        sidecar->pass_closure.sizes={};sidecar->pass_closure.reasons={};sidecar->pass_closure.empty_aborts={};
        LOG_INFO(Render_Vulkan,"PARALLEL-READONLY-HINT range_hits={} range_misses={} region_hits={} region_misses={}",
            sidecar->readonly_range_hint_hits,sidecar->readonly_range_hint_misses,sidecar->readonly_region_hint_hits,sidecar->readonly_region_hint_misses);
        sidecar->readonly_range_hint_hits=sidecar->readonly_range_hint_misses=sidecar->readonly_region_hint_hits=sidecar->readonly_region_hint_misses=0;
        sidecar->absent_sampled_attempts=sidecar->absent_sampled_accepted=sidecar->absent_sampled_rejected=sidecar->sampled_null_view=sidecar->sampled_nonnull_sampler=sidecar->sampled_nongeneral=sidecar->sampled_canonical_null=sidecar->absent_mode0_attempts=sidecar->absent_mode0_accepted=sidecar->absent_mode0_rejected=sidecar->natural_preclosed=sidecar->natural_captured=sidecar->natural_serial_fallback=sidecar->natural_binding_skip=sidecar->sampler_proof_hits=sidecar->sampler_proof_misses=sidecar->sampler_scan_steps=sidecar->sampler_scan_positives=sidecar->proof_table_builds=sidecar->proof_table_hits=sidecar->extended_clear_rejected=sidecar->fast_rejected=sidecar->no_pass_room_rejected=sidecar->serial_scope_bypassed=sidecar->owner_slot_pressure=sidecar->eligible_in_serial_scope=sidecar->eligible_in_active_scope=sidecar->eligible_at_boundary=sidecar->vertex_candidates=sidecar->vertex_preflight_draws=sidecar->vertex_backing_pass=sidecar->vertex_bad_structure=sidecar->vertex_bad_binding=sidecar->vertex_bad_pnext=sidecar->vertex_unknown_backing=sidecar->vertex_direct_ranges=sidecar->vertex_direct_attempts=sidecar->vertex_direct_matches=sidecar->descriptor_readonly_attempts=sidecar->descriptor_readonly_regions=sidecar->descriptor_readonly_imports=sidecar->descriptor_readonly_uncontained=sidecar->descriptor_readonly_unmatched=sidecar->descriptor_clip_nulls=sidecar->direct_slot_attempts=sidecar->direct_slot_accepted=sidecar->passes=sidecar->draws=sidecar->queued=sidecar->synchronous=sidecar->considered=sidecar->eligible=sidecar->unknown_resource_key=sidecar->buffer_rejected=sidecar->alias_rejected=sidecar->descriptor_rejected=sidecar->missing_sets=sidecar->preflight_samples=sidecar->preflight_wall_ns=sidecar->preflight_cpu_100ns=sidecar->preflight_cpu_samples=sidecar->drain_ns=sidecar->coordinator_cpu_100ns=sidecar->coordinator_cpu_samples=0;
    }
    LOG_INFO(Render_Vulkan, "NAT: descriptor allocation calls={} reserve hits={} unused={}; "
             "update calls left to the command thread {} (PERF-GTS-371)",
             stats.descriptor_allocate_calls, stats.descriptor_reserve_hits, Ctx().stream.descriptor_reserve.SpareCount(),
             stats.descriptor_async_updates);
    if (DescriptorAllocDiagEnabled() && descriptor_alloc_owner == this) {
        const auto& m=descriptor_alloc_metrics;
        for (u32 kind=0;kind<2;++kind) LOG_INFO(Render_Vulkan,
            "DESC-ALLOC-DIAG kind={} miss-hist-0/1/2/3/4/5/6plus={}/{}/{}/{}/{}/{}/{} cache_hits={} reserve_hits={}",
            kind,m.misses[kind][0],m.misses[kind][1],m.misses[kind][2],m.misses[kind][3],m.misses[kind][4],m.misses[kind][5],m.misses[kind][6],m.cache_hits[kind],m.reserve_hits[kind]);
        for (u32 batch=0;batch<2;++batch) for(u32 attempt=0;attempt<3;++attempt) {
            const auto& t=m.timing[batch][attempt];
            LOG_INFO(Render_Vulkan,"DESC-ALLOC-DIAG batch={} attempt={} success={} capacity={} other={} samples={} wall_ns_sum={} wall_ns_max={} cpu_samples={} cpu_100ns_sum={} cpu_100ns_max={}",
                batch,attempt,m.results[batch][attempt][0],m.results[batch][attempt][1],m.results[batch][attempt][2],t.samples,t.wall_ns,t.wall_max_ns,t.cpu_samples,t.cpu_100ns,t.cpu_max_100ns);
        }
        LOG_INFO(Render_Vulkan,"DESC-ALLOC-DIAG pool_initial={} pool_rotation={} spare={}",m.pool_initial,m.pool_rotate,Ctx().stream.descriptor_reserve.SpareCount());
        for (u32 kind=0;kind<2;++kind) LOG_INFO(Render_Vulkan,
            "DESC-BIND-DIAG kind={} sets={} runs={} multi_runs={}",
            kind,descriptor_bind_sets[kind],descriptor_bind_runs[kind],descriptor_bind_multi[kind]);
        std::fill_n(descriptor_bind_sets, 2, 0); std::fill_n(descriptor_bind_runs, 2, 0); std::fill_n(descriptor_bind_multi, 2, 0);
        descriptor_alloc_metrics={};
    }
    stats.descriptor_allocate_calls = stats.descriptor_reserve_hits = 0;
    stats.descriptor_async_updates = 0;
    if (stats.bind_phase_calls != 0 || stats.commit_phase_calls != 0) {
        const auto us = [](const auto& ns, uint64_t calls) {
            std::string text;
            for (const auto value : ns) {
                text += fmt::format("{}{:.2f}", text.empty() ? "" : "/",
                                    calls ? double(value) / 1000.0 / double(calls) : 0.0);
            }
            return text;
        };
        LOG_INFO(Render_Vulkan,
                 "DIAG-GTS-372 (10 s): us a timed draw in bindings push-constants/groups-keys/"
                 "push-descriptor/hash-lookup/allocate/copy-writes/update-descriptors/store-key/"
                 "bind-set {} ({} calls); in prepared commit stage-validation/image-freshness/"
                 "sort-cpu-writes/buffer-freshness/refresh-regions/upload-data/"
                 "image-rewrite-sources/push-data {} ({} calls)",
                 us(stats.bind_phase_ns, stats.bind_phase_calls), stats.bind_phase_calls,
                 us(stats.commit_phase_ns, stats.commit_phase_calls), stats.commit_phase_calls);
    }
    if (ahead_arena.buffer) {
        LOG_INFO(Render_Vulkan,
                 "PERF-GTS-377 (10 s): draw constants copied by job threads: {} copies, {} bound "
                 "by the recorder, {} written over before their draw (copied at commit), {} "
                 "copies refused (the GPU still needed the space)",
                 ahead_arena.copied.exchange(0), ahead_arena.bound.exchange(0, std::memory_order_relaxed),
                 ahead_arena.stale.exchange(0, std::memory_order_relaxed), ahead_arena.refused.exchange(0));
    }
    {
    std::scoped_lock long_lock{long_sets_mutex};
    Native::LockTime::LeafHold leaf_hold_1323{Native::LockTime::LeafLongSets}; // FEAT-SGT-079 (free26)
    if (long_sets.hits + long_sets.made != 0) {
        LOG_INFO(Render_Vulkan,
                 "PERF-GTS-375 (10 s): sets kept across lists: {} reused, {} made ({} in the set "
                 "of a dropped one), {} dropped (an object of theirs was destroyed), {} flushes; "
                 "{} kept in {} pools, {} waiting for the GPU",
                 long_sets.hits, long_sets.made, long_sets.rewritten, long_sets.dropped,
                 long_sets.flushes, long_sets.entries.Size(), long_sets.pools.size(),
                 long_sets.retired.size());
    }
    if (long_sets.late_hits + long_sets.late_made + long_sets.late_not_kept != 0) {
        LOG_INFO(Render_Vulkan,
                 "PERF-GTS-398 (10 s): sets looked up by pass workers: {} reused, {} made, {} "
                 "made and not kept (a handle of theirs had died)",
                 long_sets.late_hits, long_sets.late_made, long_sets.late_not_kept);
    }
    long_sets.hits = long_sets.made = long_sets.dropped = long_sets.flushes = 0;
    long_sets.rewritten = 0;
    long_sets.late_hits = long_sets.late_made = long_sets.late_not_kept = 0;
    }
    if (stats.reuse_diag_sets != 0) {
        const auto pct = [&](uint64_t n) { return 100.0 * double(n) / double(stats.reuse_diag_sets); };
        LOG_INFO(Render_Vulkan,
                 "DIAG-GTS-373 (10 s): {} graphics sets looked up; reused as now {:.1f}%; with "
                 "buffer offsets left out of the key, seen before in the same list {:.1f}%, in "
                 "the same frame {:.1f}%, in these 10 s {:.1f}% ({} distinct)",
                 stats.reuse_diag_sets, pct(stats.reuse_diag_exact), pct(stats.reuse_diag_list),
                 pct(stats.reuse_diag_frame), pct(stats.reuse_diag_window),
                 stats.reuse_diag_in_window.size());
    }
    stats.reuse_diag_sets = stats.reuse_diag_exact = stats.reuse_diag_list = 0;
    stats.reuse_diag_frame = stats.reuse_diag_window = 0;
    stats.reuse_diag_in_window.clear();
    if (const auto& c = stats.miss_diag_counts; c[0] + c[1] + c[2] + c[3] != 0) {
        static constexpr std::array<const char*, 7> names{"buffer", "offset", "range", "header",
                                                          "sampler", "view", "layout"};
        std::string text;
        for (u32 mask = 0; mask < 128; ++mask) {
            if (stats.miss_diag_by_kinds[mask] == 0) continue;
            std::string which;
            for (u32 bit = 0; bit < 7; ++bit) {
                if (mask & (1u << bit)) {
                    which += fmt::format("{}{}", which.empty() ? "" : "+", names[bit]);
                }
            }
            text += fmt::format(" {} {};", which.empty() ? "same words" : which,
                                stats.miss_diag_by_kinds[mask]);
        }
        const uint64_t compared = c[3] - stats.miss_diag_first;
        LOG_INFO(Render_Vulkan,
                 "DIAG-SGT-019 (10 s): graphics sets: {} not cacheable, {} without dynamic "
                 "buffers, {} kept sets found, {} not found. Of the not found: {} had the key "
                 "of a set made before; {} name a view never in a key before, {} a buffer, {} "
                 "a range ({} views, {} buffers, {} ranges, {} keys seen in all). Against the "
                 "nearest of the layout's last 64 new keys: {} had none; differing kinds:{} "
                 "{:.1f} words differ on average. Range samples:{}",
                 c[0], c[1], c[2], c[3], stats.miss_diag_remade, stats.miss_diag_new_view_sets,
                 stats.miss_diag_new_buffer_sets, stats.miss_diag_new_range_sets,
                 stats.miss_diag_views.size(), stats.miss_diag_buffers_seen.size(),
                 stats.miss_diag_ranges.size(), stats.miss_diag_keys.size(),
                 stats.miss_diag_first, text,
                 compared ? double(stats.miss_diag_words) / double(compared) : 0.0,
                 stats.miss_diag_samples);
    }
    stats.miss_diag_counts = {};
    stats.miss_diag_by_kinds = {};
    stats.miss_diag_first = stats.miss_diag_words = stats.miss_diag_remade = 0;
    stats.miss_diag_new_view_sets = stats.miss_diag_new_buffer_sets = 0;
    stats.miss_diag_new_range_sets = 0;
    stats.miss_diag_samples.clear();
    stats.miss_diag_sampled = 0;
    if (const auto& d = stats.miss_diag_drops; d[0] + d[1] != 0) {
        LOG_INFO(Render_Vulkan,
                 "DIAG-SGT-019 (10 s): kept sets dropped: {} for a destroyed view, {} for a "
                 "destroyed buffer, {} for another handle",
                 d[0], d[1], d[2]);
    }
    stats.miss_diag_drops = {};
    if (!stats.miss_diag_view_misses.empty()) {
        std::vector<std::pair<std::string, uint32_t>> sorted{stats.miss_diag_view_misses.begin(),
                                                             stats.miss_diag_view_misses.end()};
        std::ranges::sort(sorted, std::greater{}, &std::pair<std::string, uint32_t>::second);
        std::string text;
        for (size_t i = 0; i < sorted.size() && i < 20; ++i) {
            text += fmt::format(" {} x{};", sorted[i].first, sorted[i].second);
        }
        LOG_INFO(Render_Vulkan,
                 "DIAG-SGT-019 (10 s): sets not found, by the view that differs ({} kinds):{}",
                 sorted.size(), text);
        stats.miss_diag_view_misses.clear();
    }
    {
        std::scoped_lock recycle_lock{recycle_mutex};
        Native::LockTime::LeafHold leaf_hold_1415{Native::LockTime::LeafRecycle}; // FEAT-SGT-079 (free26)
        if (recycle_taken + recycle_made + recycle_pooled != 0) {
            LOG_INFO(Render_Vulkan,
                     "PERF-SGT-021 (10 s): per-frame texture images: {} taken from the pool, {} "
                     "made, {} put back ({} after a few idle frames); {} free, {} known; FEAT-SGT-079 "
                     "(free9): takes refused while a job begun before the image came back still ran {}; free25e: "
                     "pooled images not of their pool's shape, dropped since the start (must be 0) {}",
                     recycle_taken, recycle_made, recycle_pooled, recycle_early,
                     recycle_free, recycle_keys.size(), recycle_held,
                     recycle_wrong_shape.load(std::memory_order_relaxed));
        }
        recycle_taken = recycle_made = recycle_pooled = recycle_early = recycle_held = 0;
    }
    if (!stats.miss_diag_evicted.empty()) {
        const auto top = [](std::unordered_map<std::string, uint32_t>& counts) {
            std::vector<std::pair<std::string, uint32_t>> sorted{counts.begin(), counts.end()};
            std::ranges::sort(sorted, std::greater{}, &std::pair<std::string, uint32_t>::second);
            std::string text;
            for (size_t i = 0; i < sorted.size() && i < 14; ++i) {
                text += fmt::format(" {} x{};", sorted[i].first, sorted[i].second);
            }
            const size_t kinds = counts.size();
            counts.clear();
            return fmt::format("{} kinds:{}", kinds, text);
        };
        const std::string kinds = top(stats.miss_diag_evicted);
        LOG_INFO(Render_Vulkan, "DIAG-SGT-019 (10 s): evicted pictures: {}. By address: {}",
                 kinds, top(stats.miss_diag_evicted_at));
    }
    if (stats.mirrors_made != 0) {
        LOG_INFO(Render_Vulkan,
                 "DIAG-GTS-387 (10 s): {} mirrors made ({:.1f} MB), {} of them over existing "
                 "mirrors that held {:.1f} MB of it; largest {:.1f} MB",
                 stats.mirrors_made, stats.mirror_made_bytes / 1048576.0, stats.mirrors_regrown,
                 stats.mirror_retaken_bytes / 1048576.0, stats.mirror_largest / 1048576.0);
    }
    stats.mirrors_regrown = stats.mirror_retaken_bytes = stats.mirror_largest = 0;
    if (stats.image_check_calls != 0) {
        std::string text;
        for (const auto value : stats.image_check_ns) {
            text += fmt::format("{}{:.3f}", text.empty() ? "" : "/",
                                double(value) / 1000.0 / double(stats.image_check_calls));
        }
        LOG_INFO(Render_Vulkan,
                 "DIAG-GTS-379 (10 s): us a timed draw in the picture checks stored/last-use/"
                 "layers/rewrite/depth-twin/small-rewrite/sources {} ({} draws, {:.2f} pictures "
                 "a draw)",
                 text, stats.image_check_calls,
                 double(stats.image_check_pictures) / double(stats.image_check_calls));
    }
    stats.image_check_ns = {};
    stats.image_check_calls = stats.image_check_pictures = 0;
    stats.bind_phase_ns = {};
    stats.commit_phase_ns = {};
    stats.bind_phase_calls = stats.commit_phase_calls = 0;
    stats.descriptor_reuses = stats.descriptor_allocations = 0;
    LOG_INFO(Render_Vulkan, "DESC-HASH: {} prepared hashes reused, {} refreshed after buffer changes",
             descriptor_hash_reused, descriptor_hash_refreshed);
    descriptor_hash_reused = descriptor_hash_refreshed = 0;
    const u64 cpu_writes = stats.cpu_writes.load();
    registry->ReportUploadTally(); // DIAG-197 (diagnosis)
    if (const u64 faults = g_fault_count.exchange(0); faults != 0) {
        const auto per = [&](u32 part) {
            return g_fault_part_ns[part].exchange(0) / 1000.0 / double(faults);
        };
        LOG_INFO(Render_Vulkan, "DIAG-194: {} CPU write faults, us each in start/snapshot/unwatch/"
                 "registry/rest {:.2f}/{:.2f}/{:.2f}/{:.2f}/{:.2f}", faults, per(0), per(1), per(2),
                 per(3), per(4));
    }
    if (stats.dispatches != 0) {
        const auto per = [&](u64 ns) { return ns / 1000.0 / double(stats.dispatches); };
        LOG_INFO(Render_Vulkan, "DIAG-188: us a dispatch in pipeline/bindings/images/barrier/"
                 "record/notes {:.2f}/{:.2f}/{:.2f}/{:.2f}/{:.2f}/{:.2f}; write-backs {:.1f} ms",
                 per(stats.dispatch_part_ns[0]), per(stats.dispatch_part_ns[1]),
                 per(stats.dispatch_part_ns[2]), per(stats.dispatch_part_ns[3]),
                 per(stats.dispatch_part_ns[4]), per(stats.dispatch_part_ns[5]),
                 stats.writeback_ns / 1e6);
        LOG_INFO(Render_Vulkan, "DIAG-GT7-004 (10 s): {} dispatches: {}", stats.dispatches,
                 DispatchPartsText());
    }
    stats.dispatch_part_ns = {};
    stats.writeback_ns = 0;
    stats.dispatch_bind_ns = {};
    stats.dispatch_note_ns = {};
    stats.dispatch_refresh_ns = 0;
    stats.snapshot_bytes = stats.snapshots_made = stats.snapshots_reused = 0;
    stats.compute_texture_lookups = stats.compute_texture_hits = 0;
    stats.compute_texture_bindings = 0;
    if (stats.writeback_befores != 0 || stats.precise_writebacks != 0) {
        LOG_INFO(Render_Vulkan, "FIX-203: {} written ranges copied before the work, {} page runs "
                 "written back by compare", std::exchange(stats.writeback_befores, 0),
                 std::exchange(stats.precise_writebacks, 0));
    }
    if (stats.small_rewrites != 0) {
        LOG_INFO(Render_Vulkan, "FIX-202: {} small textures uploaded again after larger storage "
                 "writes over them", std::exchange(stats.small_rewrites, 0));
    }
    if (stats.one_off_waits != 0) {
        LOG_INFO(Render_Vulkan, "FIX-198: {} draws into pictures not drawn lately waited for their "
                 "new pipeline", std::exchange(stats.one_off_waits, 0));
    }
    if (const u64 opened = fault_ahead_pages.exchange(0); opened != 0) {
        LOG_INFO(Render_Vulkan, "PERF-GT7-030: {} write faults in region chunks written lately "
                 "opened {} more pages with them; FIX-GT7-018: {} left shut under a picture",
                 fault_ahead_faults.exchange(0), opened, fault_ahead_pictures.exchange(0));
    }
    if (downloaded_with_copy != 0) {
        LOG_INFO(Render_Vulkan, "FIX-GT7-020: {} region pages a picture's download wrote had a "
                 "copy from before ({} opened by PERF-GT7-030): copied in whole",
                 std::exchange(downloaded_with_copy, 0), std::exchange(downloaded_ahead, 0));
    }
    if (RyDiag::Enabled()) {
        if (std::string text = FaultPagesText(); !text.empty()) {
            LOG_WARNING(Render_Vulkan, "DIAG-GT7-010 (10 s): {}", text);
        }
    }
    if (stats.one_off_exempt != 0) {
        LOG_INFO(Render_Vulkan, "PERF-GT7-023: {} draws into one-off pictures of kinds always "
                 "redrawn skipped instead of waiting", std::exchange(stats.one_off_exempt, 0));
    }
    if (stats.one_off_race_skips != 0) {
        LOG_INFO(Render_Vulkan, "PERF-GTS-493: {} one-off draws skipped in a race instead of "
                 "waiting for their pipeline", std::exchange(stats.one_off_race_skips, 0));
    }
    if (stats.one_off_budget_skips != 0) {
        LOG_INFO(Render_Vulkan, "FIX-GT7-102: {} draws into pictures not drawn lately skipped "
                 "once their frame had waited its budget for one-off pipelines",
                 std::exchange(stats.one_off_budget_skips, 0));
    }
    if (stats.one_off_harmful_waits != 0) {
        LOG_INFO(Render_Vulkan, "FIX-GT7-121: {} draws into pictures of kinds seen sampled before "
                 "their redraw waited for their pipeline whatever the budget",
                 std::exchange(stats.one_off_harmful_waits, 0));
    }
    if (stats.kept_shadow_waits != 0 || stats.kept_shadow_skips != 0) {
        LOG_INFO(Render_Vulkan, "FIX-GT7-153: {} draws into whole-circuit shadow maps waited for "
                 "their pipeline ({:.1f} ms in all, {:.1f} ms at most); {} redraws in play skipped at "
                 "their frame's deadline",
                 std::exchange(stats.kept_shadow_waits, 0),
                 std::exchange(stats.kept_shadow_wait_ns, 0) / 1e6,
                 std::exchange(stats.kept_shadow_wait_max_ns, 0) / 1e6,
                 std::exchange(stats.kept_shadow_skips, 0));
    }
    SaveOneOffKinds(false); // PERF-GT7-023
    if (OneOffDiagOn()) {
        if (std::string text = OneOffText(); !text.empty()) {
            LOG_WARNING(Render_Vulkan, "DIAG-GT7-008 (10 s): {}", text);
        }
    }
    if (WritebackRaceDiag()) {
        LOG_INFO(Render_Vulkan, "DIAG-176: {} CPU write faults, {} into pending write-backs so far",
                 writeback_race_faults.exchange(0), writeback_race_hits.load());
    }
    if (stats.region_whole_pages || stats.region_writebacks || stats.region_pages_forgotten) {
        LOG_INFO(Render_Vulkan,
                 "FIX-194: region pages copied in whole {}, write-backs {} ({:.1f} MB), pages "
                 "left to the next CPU write {}",
                 stats.region_whole_pages, stats.region_writebacks,
                 stats.region_writeback_bytes / 1048576.0, stats.region_pages_forgotten);
    }
    stats.region_whole_pages = stats.region_writebacks = 0;
    stats.region_writeback_bytes = stats.region_pages_forgotten = 0;
    stats.draws = stats.dispatches = stats.skipped = stats.no_pipeline = stats.passes = 0;
    stats.indirect_draws = stats.indirect_skipped = 0;
    stats.barriers = stats.splices = stats.copied_reads = stats.copied_bytes = stats.unbound = 0;
    stats.null_images = stats.fills = stats.copies = stats.meta_clears = stats.inline_writes = 0;
    stats.source_copies = stats.draw_ns = stats.dispatch_ns = 0;
    stats.timed_draws = 0;
    stats.texture_memo_hits = stats.texture_lookups = stats.buffer_memo_hits = 0;
    stats.vertex_near = stats.vertex_skipped = 0;
    stats.prepared_used = stats.prepared_missing = 0;
    stats.prepared_rejected = {};
    stats.prepared_vertices = stats.prepared_vertices_rejected = 0;
    stats.prepared_installed = 0;
    ++stats_reset_generation;
    LOG_INFO(Render_Vulkan, "Snapshot upload memo: {} hits, {} misses, {} bytes saved",
             stats.snapshot_memo_hits, stats.snapshot_memo_misses, stats.snapshot_upload_bytes_saved);
    LOG_INFO(Render_Vulkan, "Snapshot direct compare: {} attempts, {} hits, {} faults, {} copy bytes avoided",
             stats.snapshot_direct_attempts, stats.snapshot_direct_hits, stats.snapshot_direct_faults,
             stats.snapshot_direct_bytes);
    if (SnapshotLease::Requested() && Ctx().snapshot_upload_memo) {
        auto& cache = *Ctx().snapshot_upload_memo;
#ifdef _WIN32
        static bool module_notice_reported = false;
        SnapshotLease::FirstModuleNotice notice{};
        if (!module_notice_reported && SnapshotLease::ReadFirstModuleNotice(notice)) {
            char name[512]{};
            WideCharToMultiByte(CP_UTF8, 0, notice.name, -1, name, sizeof(name), nullptr, nullptr);
            LOG_INFO(Render_Vulkan,
                "DIAG-353 snapshot module revocation: reason={} name={} base={:#x} size={}",
                notice.reason, name, notice.base, notice.size);
            module_notice_reported = true;
        }
#endif
        LOG_INFO(Render_Vulkan,
            "PERF-349 snapshot leases: hits={} bytes={} armed={} rejected={} unavailable={} "
            "poisoned={} mapping={} stack={} protection={} capacity={} first-use={} idle-retired={} proof-reused={} proof-queries={} early-write={} module-change={}",
            cache.lease_hits, cache.lease_bytes, cache.lease_armed, cache.lease_rejected,
            cache.lease_unavailable, cache.lease_poisoned, cache.lease_mapping_rejected,
            cache.lease_stack_rejected, cache.lease_protection_rejected, cache.lease_capacity_rejected,
            cache.lease_first_use_deferred,
            cache.lease_idle_retired,
            cache.lease_backing_reused, cache.lease_backing_queries,
            SnapshotLease::early_unsafe.load(), SnapshotLease::modules_changed.load());
        cache.lease_hits = cache.lease_bytes = cache.lease_armed = cache.lease_rejected = 0;
        cache.lease_unavailable = cache.lease_poisoned = cache.lease_mapping_rejected = 0;
        cache.lease_stack_rejected = cache.lease_protection_rejected = cache.lease_capacity_rejected = 0;
        cache.lease_first_use_deferred = 0;
        cache.lease_idle_retired = 0;
        cache.lease_backing_reused = cache.lease_backing_queries = 0;
        if (SnapshotLease::PoisonTraceRequested()) {
            for (unsigned bit = 0; bit < cache.poison_cause_calls.size(); ++bit)
                LOG_INFO(Render_Vulkan,
                    "DIAG-350 poison-first-cause mask={} calls={} requested_bytes={}",
                    bit == 8 ? 0u : 1u << bit,
                    cache.poison_cause_calls[bit], cache.poison_cause_bytes[bit]);
            cache.poison_cause_calls = {};
            cache.poison_cause_bytes = {};
        }
    }
    stats.snapshot_direct_attempts = stats.snapshot_direct_hits = stats.snapshot_direct_faults = stats.snapshot_direct_bytes = 0;
    stats.snapshot_memo_hits = stats.snapshot_memo_misses = stats.snapshot_upload_bytes_saved = 0;
    stats.record_ns = {};
    {
        // DIAG-GTS-401: why draws reach the recorder without a usable prepared draw.
        std::array<u64, 10> why{};
        u64 any = 0;
        for (size_t i = 0; i < why.size(); ++i) any += why[i] = prepare_stats.why[i].exchange(0);
        std::array<u64, 4> image_no{};
        for (size_t i = 0; i < image_no.size(); ++i) {
            any += image_no[i] = stats.prepared_image_no[i];
            stats.prepared_image_no[i] = 0;
        }
        const u64 buffer_changed = stats.prepared_buffer_no[0];
        const u64 buffer_lost = stats.prepared_buffer_no[1];
        stats.prepared_buffer_no[0] = stats.prepared_buffer_no[1] = 0;
        prepare_stats.missing_logged.store(0, std::memory_order_relaxed);
#if !defined(NDEBUG)
        {
            // DIAG-GTS-402: the pictures behind those counts, the ten most frequent.
            std::vector<std::pair<u64, PrepareStats::Missing>> rows;
            {
                std::scoped_lock missing_lock{prepare_stats.missing_mutex};
                rows.assign(prepare_stats.missing.begin(), prepare_stats.missing.end());
                prepare_stats.missing.clear();
            }
            std::ranges::sort(rows, [](const auto& a, const auto& b) {
                return a.second.count > b.second.count;
            });
            u64 all = 0;
            for (const auto& row : rows) all += row.second.count;
            std::string text;
            for (size_t i = 0; i < rows.size() && i < 10; ++i) {
                const auto& [address, miss] = rows[i];
                text += fmt::format(" | {:#x}+{:#x} x{} last {}x{} layers {} levels {}{} in {} "
                                    "sizes, frames {}-{}, program {:#x}",
                                    address, miss.bytes, miss.count, miss.width, miss.height,
                                    miss.layers, miss.levels, miss.depth ? " depth" : "",
                                    miss.sizes, miss.first_frame, miss.last_frame, miss.program);
            }
            if (const u64 left = prepare_stats.left_missing.exchange(0);
                left + stats.prepared_pictures_made != 0) {
                LOG_INFO(Render_Vulkan, "PERF-GTS-403 (10 s): job threads left {} pictures for "
                         "the recorder; it filled {} in at commit", left,
                         stats.prepared_pictures_made);
                stats.prepared_pictures_made = 0;
            }
            {
                // DIAG-GTS-411: after several track loads the recorder refreshed 40 times the
                // region pages (1.6 million in 10 s, 5.4 s of its time) with most of them
                // unchanged. Which regions, and what marked their pages as written.
                std::vector<std::pair<VAddr, DiagRegionRefresh>> top(diag_region_refresh.begin(),
                                                                     diag_region_refresh.end());
                diag_region_refresh.clear();
                std::ranges::sort(top, [](const auto& a, const auto& b) {
                    return a.second.pages > b.second.pages;
                });
                std::string list;
                for (size_t i = 0; i < top.size() && i < 6; ++i) {
                    list += fmt::format(" {:#x}+{:.1f}MB: {} pages in {} refreshes;", top[i].first,
                                        (top[i].second.end - top[i].first) / 1048576.0,
                                        top[i].second.pages, top[i].second.refreshes);
                }
                std::array<u64, 6> marks{};
                for (size_t i = 0; i < marks.size(); ++i) {
                    marks[i] = diag_region_marks[i].exchange(0, std::memory_order_relaxed);
                }
                LOG_INFO(Render_Vulkan,
                         "DIAG-GTS-411 (10 s): pages marked written: CPU write faults {}, unwatched "
                         "ahead of a fault {} ({} of both in regions), new mappings {}, pictures "
                         "copied back {}, picture memory over a region {}; {} regions refreshed, "
                         "most pages:{}",
                         marks[0], marks[1], marks[5], marks[2], marks[3], marks[4], top.size(),
                         list);
            }
            if (!rows.empty()) {
                LOG_INFO(Render_Vulkan, "DIAG-GTS-402 (10 s): {} misses over {} picture "
                         "addresses on job threads (frame now {}):{}", all, rows.size(), frame,
                         text);
            }
            std::vector<std::pair<u64, u64>> down(prepare_stats.turned_down_at.begin(),
                                                  prepare_stats.turned_down_at.end());
            prepare_stats.turned_down_at.clear();
            std::ranges::sort(down, [](const auto& a, const auto& b) { return a.second > b.second; });
            std::string down_text;
            for (size_t i = 0; i < down.size() && i < 8; ++i) {
                down_text += fmt::format(" {:#x} x{}", down[i].first, down[i].second);
            }
            if (!down.empty()) {
                LOG_INFO(Render_Vulkan, "DIAG-GTS-402 (10 s): prepared draws turned down for a "
                         "picture change beginning at ({} addresses):{}", down.size(), down_text);
            }
        }
#endif
        if (any + buffer_changed + buffer_lost != 0) {
            LOG_INFO(Render_Vulkan,
                     "DIAG-GTS-401 (10 s): job threads could not prepare: buffer kind {}, buffer "
                     "cut short {}, region must grow {}, written buffer without a region {}, "
                     "buffer not imported {}, composition texture {}, long array or grass {}, "
                     "depth stand-in not made {}, picture not made yet {}, storage picture {}. "
                     "Prepared draws turned down for their pictures: picture made {}, pictures "
                     "evicted {}, picture reused {}, log too short {}. For their buffers: range "
                     "changed {}, log too short {}",
                     why[0], why[1], why[2], why[3], why[4], why[5], why[6], why[7], why[8],
                     why[9], image_no[1], image_no[2], image_no[3], image_no[0], buffer_changed,
                     buffer_lost);
        }
    }
    prepare_stats.made = 0;
    prepare_stats.failed = 0;
    prepare_stats.replaced = 0;
    prepare_stats.stale = 0;
    prepare_stats.ns = 0;
    stats.gathers = stats.gathered_bytes = stats.writebacks = 0;
    stats.region_binds = stats.regions_made = stats.region_refreshes = 0;
    stats.fill_shaders = stats.rewrite_clears = stats.rewrite_uploads = 0;
    stats.rewrite_partial = stats.rewrite_fills = 0;
#if !defined(NDEBUG)
    {
        // DIAG-GTS-451: where the last 10 s of full barriers came from.
        std::scoped_lock lock{g_barrier_stats_mutex};
        std::vector<std::pair<u64, u32>> sites;
        for (const auto& [line, count] : g_barrier_sites) sites.emplace_back(count, line);
        std::ranges::sort(sites, std::greater{});
        std::vector<std::pair<u64, std::pair<u32, u64>>> draws;
        for (const auto& [key, count] : g_barrier_draws) draws.emplace_back(count, key);
        std::ranges::sort(draws, std::greater{});
        std::string site_text, draw_text;
        for (size_t i = 0; i < sites.size() && i < 10; ++i) {
            site_text += fmt::format(" line {}={}", sites[i].second, sites[i].first);
        }
        static constexpr std::array<const char*, 6> rule_names{"other", "reads-written",
                                                               "indirect-args", "pass-into-read",
                                                               "part-sources", "draw-barrier"};
        for (size_t i = 0; i < draws.size() && i < 10; ++i) {
            const auto [rule, vs] = draws[i].second;
            draw_text += fmt::format(" {}:vs {:#x}={}", rule_names[std::min<u32>(rule, 5)], vs,
                                     draws[i].first);
        }
        LOG_INFO(Render_Vulkan, "DIAG-GTS-451 full barriers (10 s) by site:{}; draws by rule:{}",
                 site_text, draw_text);
        const auto& r = g_run_barrier_reasons;
        LOG_INFO(Render_Vulkan,
                 "DIAG-GTS-452 listed dispatches (10 s): {} seen; barrier kept by other program "
                 "{}, commands between {}, foreign buffer writes {}, image work recorded {}, "
                 "write-backs due {}, writes buffers {}, attachments dirty {}",
                 r[7], r[0], r[1], r[2], r[3], r[4], r[5], r[6]);
        std::string work_sites;
        for (const auto& [line, count] : g_dispatch_work_sites) {
            work_sites += fmt::format(" line {}={}", line, count);
        }
        LOG_INFO(Render_Vulkan,
                 "DIAG-GTS-452 dispatch image work (10 s): {} dispatches; image init pending {}, "
                 "uploads pending {}, recorded during setup {} (last barrier:{})",
                 g_dispatch_work[3], g_dispatch_work[0], g_dispatch_work[1], g_dispatch_work[2],
                 work_sites);
        std::string path_text;
        static constexpr std::array<const char*, 8> stage_names{"fragment", "hull", "domain",
                                                                "vertex", "geometry", "compute",
                                                                "?", "?"};
        for (u32 st = 0; st < g_stage_buffer_paths.size(); ++st) {
            const auto& c = g_stage_buffer_paths[st];
            if (!c[0] && !c[2] && !c[4]) continue;
            path_text += fmt::format(" [sw{} {}: in place {} ({:.1f} MB, {} written, {} could "
                                     "mirror), mirror {} ({:.1f} MB), first use {} ({:.1f} MB)]",
                                     st, stage_names[st], c[0], c[1] / 1048576.0, c[6], c[7],
                                     c[2], c[3] / 1048576.0, c[4], c[5] / 1048576.0);
        }
        LOG_INFO(Render_Vulkan, "DIAG-GTS-456 shader buffer paths (10 s):{}", path_text);
        {
            std::scoped_lock drain_lock{g_drain_mutex};
            LOG_WARNING(Render_Vulkan,
                        "DIAG-GTS-460 drains (10 s): {} barriers, {} rendering scopes ended, {} "
                        "dispatches, {} graphics->compute and {} compute->graphics switches; "
                        "barriers by site:{}; scopes ended by site:{}",
                        g_cmd_barriers, g_pass_ends, g_dispatches, g_to_compute, g_to_graphics,
                        DiagTopSites(g_cmd_barrier_sites, 16), DiagTopSites(g_pass_end_sites, 16));
            g_cmd_barrier_sites.clear();
            g_pass_end_sites.clear();
            g_cmd_barriers = g_pass_ends = g_dispatches = g_to_compute = g_to_graphics = 0;
        }
        g_stage_buffer_paths = {};
        g_dispatch_work = {};
        g_dispatch_work_sites.clear();
        g_run_barrier_reasons = {};
        g_barrier_sites.clear();
        g_barrier_draws.clear();
    }
#endif
    stats.pass_barriers = stats.passes_unblocked = 0;
    stats.region_refresh_pages = stats.region_refresh_ns = 0;
    stats.guest_buffer_calls = stats.guest_buffer_ns = 0;
    stats.mirror_binds = stats.mirrors_made = stats.mirror_made_bytes = stats.mirrors_dropped = 0;
    stats.mirror_cross_address_reuses = 0;
    stats.mirrors_evicted = stats.mirror_over_budget = stats.mirror_refresh_pages = 0;
    stats.null_reasons = {};
    stats.phase_ns = {};
    (void)cpu_writes;
#else
    // DIAG-GTS-423: Release keeps only the snapshot-lease summary, and only when the lease is
    // requested (SHADGT_NATIVE_SNAPSHOT_LEASE=1), so the reuse status can be read without a Debug
    // renderer. A Debug renderer uses ucrtbased and cannot share file descriptors with the
    // Release runtime, so it fails at launch in a Release install.
    if (!SnapshotLease::Requested() || !Ctx().snapshot_upload_memo) {
        return;
    }
    static auto last_lease_report = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - last_lease_report < std::chrono::seconds{10}) {
        return;
    }
    last_lease_report = now;
    auto& cache = *Ctx().snapshot_upload_memo;
#ifdef _WIN32
    static bool module_notice_reported = false;
    SnapshotLease::FirstModuleNotice notice{};
    if (!module_notice_reported && SnapshotLease::ReadFirstModuleNotice(notice)) {
        char name[512]{};
        WideCharToMultiByte(CP_UTF8, 0, notice.name, -1, name, sizeof(name), nullptr, nullptr);
        LOG_INFO(Render_Vulkan,
                 "DIAG-353 snapshot module revocation: reason={} name={} base={:#x} size={}",
                 notice.reason, name, notice.base, notice.size);
        module_notice_reported = true;
    }
#endif
    LOG_INFO(Render_Vulkan,
             "PERF-349 snapshot leases: hits={} bytes={} armed={} rejected={} unavailable={} "
             "poisoned={} first-use={} proof-reused={} proof-queries={} early-write={} "
             "module-change={} driver={}",
             cache.lease_hits, cache.lease_bytes, cache.lease_armed, cache.lease_rejected,
             cache.lease_unavailable, cache.lease_poisoned, cache.lease_first_use_deferred,
             cache.lease_backing_reused, cache.lease_backing_queries,
             SnapshotLease::early_unsafe.load(), SnapshotLease::modules_changed.load(),
             !SnapshotLease::driver_ready.load() ? "waiting"
             : SnapshotLease::driver_grace_used.load() ? "grace" : "ready");
    cache.lease_hits = cache.lease_bytes = cache.lease_armed = cache.lease_rejected = 0;
    cache.lease_unavailable = cache.lease_poisoned = cache.lease_mapping_rejected = 0;
    cache.lease_stack_rejected = cache.lease_protection_rejected = cache.lease_capacity_rejected = 0;
    cache.lease_first_use_deferred = 0;
    cache.lease_idle_retired = 0;
    cache.lease_backing_reused = cache.lease_backing_queries = 0;
#endif
}

} // namespace Vulkan
