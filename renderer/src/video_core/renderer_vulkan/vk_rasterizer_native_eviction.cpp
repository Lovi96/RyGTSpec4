// REFACTOR-SGT-308: NativeRenderer's bind watches and image eviction, moved from vk_rasterizer_native.cpp.
#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"

namespace Vulkan {

namespace {


// FIX-GT7-153 (SHADGT_KEPT_SHADOW_MAPS=0: as before): GT7 draws one shadow map of the whole circuit
// per track (see kept_shadow_map.h), at one of a few addresses, and keeps it: the scene samples it
// beyond the real-time cascades. Two things lost it on a cold first race, for the whole visit (no
// shadow past ~100 m in a hood view, shadows "appearing" as they enter the cascades, until the
// track was entered again):
//  - PERF-GT7-023 learns kept pictures by their exact kind (size included) or by their address, and
//    only after one was skipped and sampled; until then the map's draws waited only the frame's
//    budget (FIX-GT7-102/109) and were skipped while their new pipelines built. A draw into it now
//    waits whatever was learned: without a deadline at its first drawing (the map not drawn within
//    the last frames: the whole map at a load, ~2,000 draws in one frame at Le Mans) and out of
//    play; a redraw in play keeps the frame's budget (FIX-GT7-109). Measured on an RTX 4070 only:
//    10-12 ms per new depth-only pipeline, ~40 ms in one loading frame at Le Mans.
//  - Drawn during a load that then went on for hundreds of frames of compiles, nothing sampled it
//    for 120 frames and NAT-108 dropped it; see EvictImages.
// A draw whose colour target was not drawn lately takes the general rule first (the map passes are
// depth-only).
bool KeptShadowMapsOn() {
    static const bool enabled = [] {
        const char* env = std::getenv("SHADGT_KEPT_SHADOW_MAPS");
        // Merge (shadGT): GT7's maps only. GT Sport's terrain shadow map has the same shape and
        // is kept by its own rule (EvictImages, tracked_depth).
        return Common::IsGt7() && !(env && env[0] == '0');
    }();
    return enabled;
}

// The same pictures once drawn, from their memory layout (not the draw's extent), with or without
// stencil, as KeptShadowMapTarget reads the registers.
bool KeptShadowMapImage(const VideoCore::ImageInfo& info) {
    const bool z16 = info.props.is_depth && (info.pixel_format == vk::Format::eD16Unorm ||
                                             info.pixel_format == vk::Format::eD16UnormS8Uint);
    return KeptShadowMapsOn() &&
           IsKeptShadowMapShape(z16, info.pitch, info.mips_layout[0].height, info.resources.layers,
                                info.num_samples);
}
} // namespace


void NativeRenderer::WatchBind(const Native::ImageEntry& entry, const AmdGpu::Image& tsharp,
                               bool storage, bool memo, u64 program) {
#if !defined(NDEBUG)
    if (!Native::WatchSample()) {
        return;
    }
    u32 sources = 0;
    {
        std::scoped_lock lock{const_cast<Native::ImageEntry&>(entry).sources_mutex};
        sources = static_cast<u32>(entry.sources.size());
    }
    LOG_WARNING(Render_Vulkan, "FIX-157 watch: {} {:#x} {}x{} layers {}-{} type {} fmt {}/{}{} "
                "(program {:#x}) -> {} {}x{} layers {} version {}, {} sources (frame {})",
                storage ? "store" : "sample", tsharp.Address(), tsharp.width + 1,
                tsharp.height + 1, u32(tsharp.base_array), u32(tsharp.last_array),
                u32(tsharp.GetType()), u32(tsharp.GetDataFmt()), u32(tsharp.GetNumberFmt()),
                memo ? " (memo)" : "", program, entry.from_cpu ? "texture" : "target",
                entry.info.size.width, entry.info.size.height, entry.info.resources.layers,
                entry.write_version.load(), sources, frame);
    if (entry.from_cpu) {
        // DIAG-223 (diagnosis): whether the texture's memory still holds what was uploaded, and
        // which of its layers differ (CPU writes the page watch missed show here).
        const bool unchanged = registry->MemoryUnchanged(const_cast<Native::ImageEntry&>(entry));
        std::string layers;
        const u64 layer_size = entry.info.resources.layers > 1
                                   ? entry.info.guest_size / entry.info.resources.layers
                                   : 0;
        if (!unchanged && layer_size >= 4096) {
            static std::unordered_map<VAddr, std::vector<u64>> seen;
            auto& hashes = seen[entry.info.guest_address];
            hashes.resize(entry.info.resources.layers);
            u32 changed = 0;
            for (u32 l = 0; l < entry.info.resources.layers; ++l) {
                const u64 h = Core::HashGuestBytes(entry.info.guest_address + l * layer_size,
                                                   layer_size);
                if (hashes[l] != 0 && hashes[l] != h && changed++ < 12) {
                    layers += fmt::format(" {}", l);
                }
                hashes[l] = h;
            }
            layers += fmt::format(" ({} layers changed since the last bind)", changed);
        }
        LOG_WARNING(Render_Vulkan, "DIAG-223: texture {:#x} memory {} the upload (uploads {}){}",
                    entry.info.guest_address, unchanged ? "matches" : "DIFFERS FROM",
                    u32(entry.total_uploads), layers);
    }
#endif
}

bool NativeRenderer::SeqTracedIn(const Native::ImageEntry* entry) const {
    // DIAG-208 (diagnosis, SHADGT_DIAG_SEQ=<hex lo>-<hex hi>[,<every>[,<count>]]): in <count>
    // frames of every <every> (4 of 600 if not given), each bind, draw, dispatch, rewrite and
    // copy-in of the pictures starting in that range, with the mips and layers it covers.
    struct Config {
        VAddr lo = 0;
        VAddr hi = 0;
        u64 every = 600;
        u64 count = 4;
    };
    static const Config config = [] {
        Config c;
        const char* env = Common::DiagEnv("SHADGT_DIAG_SEQ");
        if (!env || !*env) {
            return c;
        }
        char* end = nullptr;
        c.lo = std::strtoull(env, &end, 16);
        c.hi = end && *end == '-' ? std::strtoull(end + 1, &end, 16) : c.lo + 1;
        if (end && *end == ',') {
            c.every = std::max<u64>(std::strtoull(end + 1, &end, 10), 1);
        }
        if (end && *end == ',') {
            c.count = std::strtoull(end + 1, &end, 10);
        }
        return c;
    }();
    return entry && config.lo < config.hi && entry->info.guest_address >= config.lo &&
           entry->info.guest_address < config.hi && frame % config.every < config.count;
}

void NativeRenderer::SeqBind(const Native::ImageEntry& entry, const AmdGpu::Image& tsharp,
                             bool storage, u64 program) {
    if (!storage && !entry.from_cpu && OneOffTrackOn()) {
        // DIAG-GT7-008, PERF-GT7-023: a picture the GPU drew, sampled.
        const_cast<Native::ImageEntry&>(entry).sampled_frame.store(frame,
                                                                   std::memory_order_relaxed);
    }
#ifdef SHADGT_DIAGNOSTICS
    if (!storage) {
        entry.race_read_frame = frame; // DIAG-SGT-071 (diagnostics builds only): a recorded read
    }
#endif
    if (!SeqTraced(&entry)) {
        return;
    }
    LOG_WARNING(Render_Vulkan, "DIAG-208: frame {} {} T# {:#x} {}x{} mips {}-{} layers {}-{} "
                "(program {:#x}) -> {} {:#x} {}x{} mips {} layers {} v{} @{}", frame,
                storage ? "store" : "sample", tsharp.Address(), tsharp.width + 1,
                tsharp.height + 1, u32(tsharp.base_level), u32(tsharp.last_level),
                u32(tsharp.base_array), u32(tsharp.last_array), program,
                entry.from_cpu ? "texture" : "target", entry.info.guest_address,
                entry.info.size.width, entry.info.size.height, entry.info.resources.levels,
                entry.info.resources.layers, entry.write_version.load(),
                static_cast<const void*>(&entry));
}

void NativeRenderer::ProbeWatchedPictures() {
#if !defined(NDEBUG)
    // FIX-156 (diagnosis, SHADGT_NATIVE_WATCH_TEXTURE): what the pictures at the watched address
    // hold, every half second (read back from the GPU), to see when one loses its content.
    const auto& watched_list = Native::WatchedTextures();
    if (watched_list.empty()) {
        return;
    }
    const u64 done = r.scheduler.GetWorkSemaphore()->KnownGpuTick();
    for (auto it = probes.begin(); it != probes.end();) {
        if (it->tick > done) {
            ++it;
            continue;
        }
        it->buffer->Invalidate(0, it->size);
        const u8* bytes = it->buffer->Mapped();
        const u64 count = it->size / 4;
        double sum = 0;
        float lo = std::numeric_limits<float>::max(), hi = std::numeric_limits<float>::lowest();
        u64 zeros = 0;
        // FIX-171: B10G11R11 pictures (GT Sport's light cubes) as their mean colour channel.
        const auto small_float = [](u32 bits, u32 mantissa_bits) {
            const u32 e = bits >> mantissa_bits;
            const float m = float(bits & ((1u << mantissa_bits) - 1)) / float(1u << mantissa_bits);
            return e == 0 ? std::ldexp(m, -14) : e == 31 ? 0.0f : std::ldexp(1.0f + m, int(e) - 15);
        };
        for (u64 i = 0; i < count; ++i) {
            float v;
            std::memcpy(&v, bytes + i * 4, 4);
            if (it->packed_r11g11b10) {
                u32 word;
                std::memcpy(&word, bytes + i * 4, 4);
                v = (small_float(word & 0x7ff, 6) + small_float((word >> 11) & 0x7ff, 6) +
                     small_float(word >> 22, 5)) / 3.0f;
            }
            if (!std::isfinite(v)) {
                continue;
            }
            sum += v;
            lo = std::min(lo, v);
            hi = std::max(hi, v);
            zeros += v == 0.0f ? 1 : 0;
        }
        if (it->packed_r11g11b10 && it->layers != 0) {
            // FIX-171: per mip, the mean of each layer (untiled copy, mip after mip).
            std::string text;
            u64 at = 0;
            for (u32 mip = 0; mip < it->mips; ++mip) {
                const u64 w = std::max(it->width >> mip, 1u), h = std::max(it->height >> mip, 1u);
                text += fmt::format(" m{}:", mip);
                u64 non_finite = 0; // DIAG-177: texels with an Inf/NaN channel (exponent 31)
                float largest = 0.0f;
                for (u32 layer = 0; layer < it->layers; ++layer) {
                    double layer_sum = 0;
                    for (u64 i = 0; i < w * h && (at + i + 1) * 4 <= it->size; ++i) {
                        u32 word;
                        std::memcpy(&word, bytes + (at + i) * 4, 4);
                        if (((word >> 6) & 0x1f) == 31 || ((word >> 17) & 0x1f) == 31 ||
                            ((word >> 27) & 0x1f) == 31) {
                            ++non_finite;
                        }
                        const float value = (small_float(word & 0x7ff, 6) +
                                             small_float((word >> 11) & 0x7ff, 6) +
                                             small_float(word >> 22, 5)) / 3.0f;
                        largest = std::max(largest, value);
                        layer_sum += value;
                    }
                    at += w * h;
                    text += fmt::format(" {:.3f}", layer_sum / double(w * h));
                }
                text += fmt::format(" (max {:.1f}, {} Inf/NaN)", largest, non_finite);
            }
            if (it->layers == 1 && it->height >= 3) {
                // A plain picture (the frame's main view): its top, middle and bottom thirds.
                const u64 w = it->width, third = it->height / 3;
                std::array<double, 3> part{};
                for (u32 band = 0; band < 3; ++band) {
                    for (u64 y = band * third; y < (band + 1) * third; ++y) {
                        for (u64 x = 0; x < w; ++x) {
                            u32 word;
                            std::memcpy(&word, bytes + (y * w + x) * 4, 4);
                            part[band] += (small_float(word & 0x7ff, 6) +
                                           small_float((word >> 11) & 0x7ff, 6) +
                                           small_float(word >> 22, 5)) / 3.0f;
                        }
                    }
                    part[band] /= double(third * w);
                }
                text += fmt::format(" thirds: {:.4f} {:.4f} {:.4f}", part[0], part[1], part[2]);
            }
            LOG_WARNING(Render_Vulkan, "FIX-171 watch: frame {}: {} {:#x} {}x{} version {}:{}",
                        it->frame, it->target ? "target" : "texture", it->address, it->width,
                        it->height, it->version, text);
            it = probes.erase(it);
            continue;
        }
        LOG_WARNING(Render_Vulkan, "FIX-156 watch: frame {}: {} {:#x} {}x{} version {} holds "
                    "mean {:.4f} min {:.4f} max {:.4f}, {} of {} words zero (as 32-bit floats)",
                    it->frame, it->target ? "target" : "texture", it->address, it->width,
                    it->height,
                    it->version, count ? sum / count : 0.0, lo, hi, zeros, count);
        it = probes.erase(it);
    }
    // FIX-171 (diagnosis, SHADGT_NATIVE_WATCH_EVERY=<frames>): how often (every 30 frames).
    static const u64 every = [] {
        const char* env = Common::DiagEnv("SHADGT_NATIVE_WATCH_EVERY");
        return env && *env ? std::max<u64>(std::strtoull(env, nullptr, 0), 1) : u64{30};
    }();
    if (frame % every != 0 || probes.size() >= (every >= 30 ? 1u : 16u)) {
        return;
    }
    Begin();
    for (const VAddr watched : watched_list) {
        registry->ForEachOverlapping(watched, watched + 1, [&](Native::ImageEntry& entry) {
            if (entry.info.guest_address != watched || !entry.image ||
                entry.info.num_samples != 1) {
                return;
            }
            const bool packed = entry.info.pixel_format == vk::Format::eB10G11R11UfloatPack32;
            const auto& desc = entry.image->Desc();
            // FIX-171 (SHADGT_NATIVE_WATCH_RECT=x,y,w,h): of a plain picture only that rectangle.
            static const std::array<u32, 4> rect = [] {
                std::array<u32, 4> r{};
                if (const char* env = Common::DiagEnv("SHADGT_NATIVE_WATCH_RECT"); env && *env) {
                    std::sscanf(env, "%u,%u,%u,%u", &r[0], &r[1], &r[2], &r[3]);
                }
                return r;
            }();
            const bool in_rect = packed && rect[2] != 0 && rect[3] != 0 && desc.mips == 1 &&
                                 desc.layers <= 1 && rect[0] + rect[2] <= desc.width &&
                                 rect[1] + rect[3] <= desc.height;
            u64 untiled = 0;
            for (u32 mip = 0; mip < desc.mips; ++mip) {
                untiled += u64(std::max(desc.width >> mip, 1u)) *
                           std::max(desc.height >> mip, 1u) * std::max(desc.layers, 1u) * 4;
            }
            if (in_rect) {
                untiled = u64(rect[2]) * rect[3] * 4;
            }
            const u64 size = packed ? untiled : entry.info.guest_size;
            auto buffer = device->CreateBuffer({.size = size,
                                                .usage = Native::Rhi::BufferUsageStorage |
                                                         Native::Rhi::BufferUsageTransferDst,
                                                .memory = Native::Rhi::MemoryKind::Readback,
                                                .name = "watch probe"});
            if (!buffer || !buffer->Mapped()) {
                return;
            }
            GlobalBarrier();
            if (in_rect) {
                const vk::BufferImageCopy region{
                    .bufferOffset = 0,
                    .imageSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor,
                                      .mipLevel = 0,
                                      .baseArrayLayer = 0,
                                      .layerCount = 1},
                    .imageOffset = {s32(rect[0]), s32(rect[1]), 0},
                    .imageExtent = {rect[2], rect[3], 1},
                };
                Ctx().stream.cmd.copyImageToBuffer(
                    vk::Image{Handle<VkImage_T>(entry.image->NativeHandle())},
                    vk::ImageLayout::eGeneral,
                    vk::Buffer{Handle<VkBuffer_T>(buffer->NativeHandle())}, region);
                Ctx().stream.list->Barrier(Native::Rhi::ScopeTransfer, Native::Rhi::ScopeHost);
                probes.push_back({std::move(buffer), r.scheduler.CurrentTick() + 1, size, frame,
                                  entry.write_version.load(), rect[2], rect[3], !entry.from_cpu,
                                  watched, true, 1, 1});
            } else if (packed) {
                // FIX-171: each mip with all its layers, untiled.
                std::vector<vk::BufferImageCopy> regions;
                u64 offset = 0;
                for (u32 mip = 0; mip < desc.mips; ++mip) {
                    const u32 w = std::max(desc.width >> mip, 1u);
                    const u32 h = std::max(desc.height >> mip, 1u);
                    regions.push_back(vk::BufferImageCopy{
                        .bufferOffset = offset,
                        .imageSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor,
                                          .mipLevel = mip,
                                          .baseArrayLayer = 0,
                                          .layerCount = std::max(desc.layers, 1u)},
                        .imageExtent = {w, h, 1},
                    });
                    offset += u64(w) * h * std::max(desc.layers, 1u) * 4;
                }
                Ctx().stream.cmd.copyImageToBuffer(
                    vk::Image{Handle<VkImage_T>(entry.image->NativeHandle())},
                    vk::ImageLayout::eGeneral,
                    vk::Buffer{Handle<VkBuffer_T>(buffer->NativeHandle())}, regions);
                Ctx().stream.list->Barrier(Native::Rhi::ScopeTransfer, Native::Rhi::ScopeHost);
                probes.push_back({std::move(buffer), r.scheduler.CurrentTick() + 1, size, frame,
                                  entry.write_version.load(), desc.width, desc.height,
                                  !entry.from_cpu, watched, true, desc.mips,
                                  std::max(desc.layers, 1u)});
            } else {
                auto copies = Native::MipCopies(entry.info);
                Ctx().stream.list->CopyImageToBuffer(entry.image.get(), buffer.get(), copies);
                Ctx().stream.list->Barrier(Native::Rhi::ScopeTransfer, Native::Rhi::ScopeHost);
                Ctx().stream.pipelines.Invalidate();
                Ctx().stream.so_known = false; // SO-010
                ForgetBindings(Ctx().stream); // OPT-014
                probes.push_back({std::move(buffer), r.scheduler.CurrentTick() + 1, size, frame,
                                  entry.write_version.load(), entry.info.size.width,
                                  entry.info.size.height, !entry.from_cpu, watched, false});
            }
        });
    }
#endif
}

void NativeRenderer::EvictImages() {
    DrainBinder(); // FEAT-SGT-022: no set the binder keeps names a view dropped here
    if (Ctx().stream.fb_open) EndRendering(); // PERF-GT7-426
    ReleaseFeedbackHold(Ctx().stream); // PERF-SGT-448: no held picture is dropped
    Native::SlowCallTrace<4> trace{true, "frame-retirement",
        {"completed-views", "cold-mirrors", "kept-textures", "cold-images"}};
    ProbeWatchedPictures(); // FIX-156 (diagnosis)
    {
        // PERF-GT7-052: each frame, the per-frame textures uploaded since are looked at again:
        // stale, the next use uploads them, and NAT-109 skips the copy when their bytes are
        // unchanged.
        std::vector<std::pair<VAddr, u64>> polled;
        {
            std::scoped_lock lock{polled_mutex};
            polled.swap(polled_textures);
        }
        for (const auto& [address, size] : polled) {
            registry->Invalidate(address, size, Native::ImageRegistry::Stale::CpuWrite);
        }
    }
    // NAT-108: images not used for two seconds go (GT Sport's scratch pool holds render
    // targets of ever-changing sizes: the UI's blur panels, effects).
    constexpr u64 KeepFrames = 120;
    const u64 tick = r.scheduler.CurrentTick();
    {
        const u64 done = r.scheduler.GetWorkSemaphore()->KnownGpuTick();
        while (!retired_views.empty() && retired_views.front().first <= done) {
            Native::DeadHandles::Note(
                static_cast<VkImageView>(*retired_views.front().second)); // PERF-GTS-375
            retired_views.pop_front();
        }
    }
    if (frame <= KeepFrames) {
        return;
    }
    trace.Next(1);
    // Read-only mirrors are reloadable copies, unlike GPU-written regions and images.
    // Reclaim a scene's cold mirrors even below the capacity budget; waiting until the
    // budget fills otherwise keeps every track's peak resident through later menus.
    constexpr u64 MirrorIdleFrames = 600;
    std::vector<std::pair<VAddr, u64>> cold_mirrors;
    if (frame % 30 == 0) {
        std::shared_lock map_lock{buffer_map_mutex};
        for (const auto& [base, mirror] : mirrors) {
            if (frame > mirror.used_frame && frame - mirror.used_frame > MirrorIdleFrames) {
                cold_mirrors.emplace_back(mirror.begin, mirror.end - mirror.begin);
            }
        }
    }
    // Mirror collection keeps its original cadence. Image retirement below is
    // incremental instead of concentrating 30 frames of retirement in one frame.
    for (const auto& [address, bytes] : cold_mirrors) {
        NATIVE_DIAGNOSTIC(++stats.mirrors_evicted);
        DropMirrors(address, bytes); // invalidates bindings; existing GPU-safe destruction
    }
    // FIX-157: a picture the GPU wrote stays past its idle time
    // while nothing else writes its memory: its pixels exist nowhere else (the GPU's writes stay
    // in the picture, not in guest memory). GT Sport bakes its light probes (two cube arrays of
    // 322 32x32 cubes, at 0x107aee1400 and 0x108626d400) with compute shaders while a race
    // loads; nothing read them for about three seconds around the start, they were dropped, the
    // race's textures there uploaded the zeros of guest memory, and the scene's ambient light
    // went: a dark, blue cockpit and world, with the odd warm frame. It is kept when guest memory
    // still holds what it held when the picture was made (nothing but the GPU wrote there:
    // keeping pictures whose memory the CPU had reused drew stale pictures, and writing them
    // back overwrote shader code the game had loaded there), no newer picture overlaps it, and
    // GPU work wrote no part of its memory since; from then on its pages are watched, and a CPU
    // write, an unmap or GPU work there lets it go. A baked image may be written in just one
    // frame and sampled much later; its short initial use does not make its GPU contents
    // disposable. Include room for the persistent 221 MB terrain shadow map alongside the
    // lighting probes; dropping that map makes its texture reload only the initial clear.
    // Kept images take at most 512 MB.
    constexpr u64 KeptBudget = 512ull << 20;
    u32 newly_kept = 0;
    const auto keep = [&](Native::ImageEntry& entry) {
        if (entry.from_cpu || !entry.image || entry.reused.load(std::memory_order_relaxed)) {
            return false;
        }
        const u64 version = entry.write_version.load(std::memory_order_relaxed);
        if (version == 0 || entry.foreign_clock.load(std::memory_order_relaxed) > version) {
            return false;
        }
        const VAddr address = entry.info.guest_address;
        const u64 size = std::max<u64>(entry.info.guest_size, 1);
        bool superseded = false;
        registry->ForEachOverlapping(address, address + size, [&](Native::ImageEntry& other) {
            superseded |= &other != &entry && !other.from_cpu &&
                          !other.reused.load(std::memory_order_relaxed) &&
                          other.write_version.load(std::memory_order_relaxed) > version;
        });
        if (superseded) {
            return false;
        }
        if (entry.kept.load(std::memory_order_relaxed)) {
            return true;
        }
        // Merge (shadGT): the two games keep their own rule. GT Sport's: any picture whose memory is
        // unchanged, and a depth map without a hash while its backing is watched. GT7's: FIX-157's
        // rule with its 60 frames of use, its circuit shadow maps on a budget of their own
        // (FIX-GT7-153) and the volumes of the PS4 Pro mode (NEO-GT7-010).
        if (!Common::IsGt7()) {
        // A persistent depth map may live in GPU-only guest memory: there is no complete CPU
        // hash, and the region still holds its initial clear rather than the rendered depth.
        // Keep that authoritative image only when its backing has been watched since the first
        // upload and no CPU write or unmap occurred. The foreign-write and budget guards above
        // still apply; ordinary CPU-backed images continue to require an unchanged hash.
        const bool tracked_depth = entry.info.props.is_depth && entry.content_hash == 0 &&
                                   entry.guest_writes_tracked &&
                                   !entry.guest_modified.load(std::memory_order_seq_cst);
        if (kept_bytes + size > KeptBudget ||
            (!tracked_depth && !registry->MemoryUnchanged(entry))) {
            return false;
        }
        entry.kept.store(true, std::memory_order_seq_cst);
        if (tracked_depth && entry.guest_modified.load(std::memory_order_seq_cst)) {
            entry.kept.store(false, std::memory_order_relaxed);
            return false;
        }
        } else {
        // NEO-GT7-010: a volume (a 3D picture) the GPU baked stays whatever its time in use: GT7
        // bakes its 64x64x64 colour-grading LUT once (cs 0x5da04de1, at 0x1009c00000) in the
        // menus, samples it for under a second, then draws no 3D scene for two seconds; it was
        // dropped, the tonemap read the guest memory's bytes instead and the PS4 Pro mode's scene
        // stayed black for the rest of the session. Scratch-pool pictures are 2D. In the PS4 Pro
        // mode only, so the base PS4 mode keeps its behaviour: SHADGT_NATIVE_KEEP_VOLUMES=1 keeps
        // them in every mode, =0 in none (as before).
        static const bool keep_volumes = [] {
            const char* env = std::getenv("SHADGT_NATIVE_KEEP_VOLUMES");
            if (env && env[0] == '0') {
                return false;
            }
            return (env && env[0] == '1') || Libraries::Kernel::sceKernelIsNeoMode() != 0;
        }();
        const bool volume = keep_volumes && entry.info.type == AmdGpu::ImageType::Color3D;
        // FIX-GT7-153, second part: a circuit's shadow map stays whatever its time in use. On a cold
        // first race at Le Mans GT7 drew it (frame 6071) while the load went on for a few hundred
        // more frames of compiles; nothing sampled it for 120 frames, it was dropped, and the race
        // uploaded its guest memory instead (the clear value: no shadow past the cascades) for the
        // whole visit. FIX-157 could not keep it: no hash of its memory exists (the map is born from
        // a fill, FIX-GT7-036, and its memory is GPU-only), so MemoryUnchanged never vouches for it.
        // It is kept while no snapshot of its memory says otherwise. The NAT-114 region's own page
        // watch turns a CPU write into a release; an unmap, a newer picture over it, or GPU work
        // into part of its memory (ForeignWrite) let it go; a whole fill or copy at its address
        // becomes a pending clear or upload, as for any target. A budget of its own, an eighth of
        // the video memory setting between 256 and 512 MB, so FIX-157's pictures keep theirs; over
        // it, the least recently used kept map goes first (only the current track's matters).
        if (KeptShadowMapImage(entry.info)) {
            static const u64 shadow_budget = [] {
                const u64 vram = Instance::VideoMemorySettingBytes();
                return vram != 0 ? std::clamp<u64>(vram / 8, u64{256} << 20, u64{512} << 20)
                                 : u64{512} << 20;
            }();
            if (entry.content_hash != 0 && !registry->MemoryUnchanged(entry)) {
                return false;
            }
            while (kept_shadow_bytes + size > shadow_budget) {
                Native::ImageEntry* oldest = nullptr;
                registry->ForEachOverlapping(0, ~VAddr{0}, [&](Native::ImageEntry& other) {
                    if (&other != &entry && other.kept.load(std::memory_order_relaxed) &&
                        KeptShadowMapImage(other.info) &&
                        (!oldest || other.last_use.load(std::memory_order_relaxed) <
                                        oldest->last_use.load(std::memory_order_relaxed))) {
                        oldest = &other;
                    }
                });
                if (!oldest) {
                    break;
                }
                oldest->kept.store(false, std::memory_order_relaxed);
                kept_shadow_bytes -=
                    std::min<u64>(kept_shadow_bytes, std::max<u64>(oldest->info.guest_size, 1));
                LOG_WARNING(Render_Vulkan,
                            "FIX-GT7-153: the shadow map at {:#x} ({}x{}, last used at frame {}) is "
                            "no longer kept, to keep the one at {:#x}",
                            oldest->info.guest_address, oldest->info.size.width,
                            oldest->info.size.height,
                            oldest->last_use.load(std::memory_order_relaxed), address);
            }
            if (kept_shadow_bytes + size > shadow_budget) {
                static std::atomic<u32> refused{};
                if (const u32 n = refused++; n < 20 || n % 100 == 0) {
                    LOG_WARNING(Render_Vulkan,
                                "FIX-GT7-153: the shadow map at {:#x} ({}x{}, {:.1f} MB) can't be "
                                "kept: {:.1f} MB kept of {:.1f} MB",
                                address, entry.info.size.width, entry.info.size.height,
                                size / 1048576.0, kept_shadow_bytes / 1048576.0,
                                shadow_budget / 1048576.0);
                }
                return false;
            }
            entry.kept.store(true, std::memory_order_relaxed);
            kept_shadow_bytes += size;
            if (entry.content_hash != 0) {
                WatchPages(address, size);
            }
            static std::atomic<u32> shadow_logged{};
            if (const u32 n = shadow_logged++; n < 20 || n % 100 == 0) {
                LOG_WARNING(Render_Vulkan,
                            "FIX-GT7-153: the shadow map at {:#x} ({}x{}) stays past its idle time "
                            "(drawn at frame {}, last used at frame {}, frame {})",
                            address, entry.info.size.width, entry.info.size.height,
                            entry.made_frame, entry.last_use.load(std::memory_order_relaxed),
                            frame);
            }
            return true;
        }
        // FIX-GT7-337 (SHADGT_KEPT_LIGHT_PROBES=0: as before): so does the array of a circuit's light
        // probes. GT7 fills both of Autopolis's while the track loads, all in one frame (2227), and the
        // race first read them at frame 2516; dropped in between, they came back from guest memory,
        // which holds zeros, and every car lit by them (beyond 30 m) was black in the shade.
        static const bool keep_probes = [] {
            const char* env = std::getenv("SHADGT_KEPT_LIGHT_PROBES");
            return !(env && env[0] == '0');
        }();
        const auto& info = entry.info;
        const bool probe_array =
            keep_probes && IsBakedProbeArrayShape(info.props.is_depth, info.size.width, info.size.height,
                                                  info.resources.layers, info.num_samples);
        if ((!volume && !probe_array &&
             entry.last_use.load(std::memory_order_relaxed) < entry.made_frame + 60) ||
            kept_bytes + size > KeptBudget || !registry->MemoryUnchanged(entry)) {
            return false;
        }
        entry.kept.store(true, std::memory_order_relaxed);
        static std::atomic<u32> probes_logged{};
        if (probe_array && probes_logged++ < 20) {
            LOG_WARNING(Render_Vulkan,
                        "FIX-GT7-337: the light probes at {:#x} ({}x{}, {} layers) stay past their idle "
                        "time (drawn at frame {}, frame {})",
                        address, info.size.width, info.size.height, info.resources.layers,
                        entry.made_frame, frame);
        }
        }
        kept_bytes += size;
        WatchPages(address, size);
        ++newly_kept;
#if !defined(NDEBUG)
        if (Native::WatchedTexture(address, address + 1)) {
            LOG_WARNING(Render_Vulkan, "FIX-157 watch: {:#x} kept (version {}, frame {})",
                        address, version, frame);
        }
#endif
        return true;
    };
    trace.Next(2);
    // PERF-GT7-005: textures the game loaded stay past their idle time, the most recently used
    // first, up to a budget (SHADGT_NATIVE_KEEP_TEXTURES_MB, 2048; 0 as before). Their pages are
    // watched, so a CPU write or an unmap still uploads them again at their next use. GT7's
    // license tests left the track's textures unused for over 4 s while a retry reloaded, and
    // at ~4 s into the next attempt 50-120 MB of them were made and uploaded again.
    // VRAM-KEEP-001: the 2048 MB default was tuned for GT7 on larger cards. On an 8 GB RX 7600
    // GT Sport (with MR !20) then ran out of device memory for a 257 MB native buffer and
    // aborted, so without the variable the budget is an eighth of the device-local budget,
    // still at most 2048 MB (about 0.9 GB on an 8 GB card).
    static const u64 texture_budget = [this] {
        const char* env = std::getenv("SHADGT_NATIVE_KEEP_TEXTURES_MB");
        if (env && *env) {
            return std::strtoull(env, nullptr, 10) << 20;
        }
        if (VideoCore::CurrentTitleDefaults().kept_textures_from_vram_setting) {
            // FIX-GT7-030 (NAT-VRAM-001), GT7: what the video memory setting can free here: idle
            // textures take at most half of it (not below the budget's 1 GB floor).
            const u64 vram = Instance::VideoMemorySettingBytes();
            return vram != 0 ? std::min(u64{2048} << 20, std::max<u64>(vram, u64{1} << 30) / 2)
                             : u64{2048} << 20;
        }
        const u64 scaled = r.instance.GetTotalMemoryBudget() / 8;
        const u64 budget = std::min<u64>(u64{2048} << 20, scaled ? scaled : u64{2048} << 20);
        LOG_INFO(Render_Vulkan, "VRAM-KEEP-001: idle textures kept up to {} MB", budget >> 20);
        return budget;
    }();
    // PERF-GT7-011: only textures the game loaded and left alone: uploaded at most twice, never
    // rewritten by GPU work nor made of targets, and at most 4 at one address. Keeping every idle
    // texture kept those GT7 makes in its scratch pool (0x100a0b0000, a new layout every few
    // frames, rewritten by compute passes): 2,600 pictures at that one address after 19 minutes,
    // walked by every lookup, CPU write and GPU write there (ImageRegistry::Find took 5% of the
    // recorder; 2.5 million textures made stale by CPU writes every 10 s).
    const auto loaded_texture = [](Native::ImageEntry& entry) {
        if (entry.total_uploads.load(std::memory_order_relaxed) > 2 ||
            entry.force_upload.load(std::memory_order_relaxed) ||
            entry.gpu_backing_written.load(std::memory_order_acquire) ||
            entry.foreign_clock.load(std::memory_order_relaxed) != 0) {
            return false;
        }
        std::scoped_lock lock{entry.sources_mutex};
        return entry.sources.empty();
    };
    // PERF-GTS-450: choosing the kept set walked and sorted every image the registry holds
    // (thousands in a race) on the recorder thread each frame: frame retirement took ~1.5 ms in
    // every frame. The walk now covers a few shards per frame and a full walk chooses the set
    // again (about every 22 frames; the idle set changes slowly, KeepFrames is 120). A texture
    // that goes idle in between is kept when eviction meets it, while the budget allows.
    // Entries are keys only, never read through: one may be gone by the end of a walk.
    auto& kept_textures = kept_texture_cache;
    // PERF-SGT-474, PERF-GT7-767: one a frame (a full walk: 64 frames); 3 was 0.4 % of the recorder.
    constexpr u32 kept_shards = 1;
    // VRAM-PRESSURE-001: a device allocation failed (a heavy track's 257 MB buffer on an 8 GB
    // card, 17 failures and then an abort, while up to 805 MB of idle textures were kept).
    // This pass keeps none of them, so the next attempt finds the room.
    const bool pressure = Native::Rhi::g_device_memory_pressure.exchange(false,
                                                                         std::memory_order_relaxed);
    // FIX-SGT-140: rate-limited; under lasting pressure this came every frame.
    static std::atomic<u32> pressure_logged{};
    if (pressure && OutOfMemoryLogDue(pressure_logged)) {
        LOG_WARNING(Render_Vulkan, "VRAM-PRESSURE-001: device memory ran out; idle textures are "
                                   "released instead of kept");
    }
    // FIX-SGT-140 (RyGT #103): that was not enough on an 8 GB card at a track change while
    // shaders compiled: the pass still retired at most 16 pictures, from 8 of the 64 shards, and
    // kept per-frame textures in the recycle pool. Under pressure it now goes through every
    // shard with no cap, lets textures from the CPU go after PressureIdleFrames (they upload
    // again from guest memory; what the GPU drew keeps KeepFrames) and empties the pool.
    constexpr u64 PressureIdleFrames = 30;
    if (pressure && RecycleFrameTextures()) {
        u32 dropped = 0;
        std::scoped_lock lock{views_mutex};
        std::scoped_lock recycle_lock{recycle_mutex};
        for (auto& [key, pool] : recycle_pool) {
            for (auto& free : pool) {
                for (auto& record : free.records) {
                    retired_views.emplace_back(tick, std::move(record.view));
                }
                if (free.image) recycle_keys.erase(free.image->NativeHandle());
                ++dropped;
            }
            pool.clear(); // the images go once the GPU is done with them
        }
        recycle_free = 0;
        if (dropped != 0) {
            LOG_WARNING(Render_Vulkan, "FIX-SGT-140: {} pooled per-frame textures released",
                        dropped);
        }
    }
    if (pressure || texture_budget == 0) {
        kept_textures.clear();
        kept_texture_scan.clear();
        kept_texture_shard = 0;
        kept_texture_bytes = 0;
    } else {
        const u32 shards = Native::ImageRegistry::ShardCount();
        for (u32 i = 0; i < kept_shards && kept_texture_shard < shards; ++i) {
            registry->ForEachImageInShard(kept_texture_shard++, [&](Native::ImageEntry& entry) {
                const u64 last_use = entry.last_use.load(std::memory_order_relaxed);
                if (entry.from_cpu && entry.image && last_use < frame - KeepFrames &&
                    loaded_texture(entry)) {
                    kept_texture_scan.push_back({&entry, last_use,
                                                 std::max<u64>(entry.info.guest_size, 1),
                                                 entry.info.guest_address});
                }
            });
        }
        if (kept_texture_shard >= shards) {
            std::ranges::sort(kept_texture_scan, std::greater{},
                              &KeptTextureCandidate::last_use);
            kept_textures.clear();
            std::unordered_map<VAddr, u32> kept_at;
            u64 bytes = 0;
            for (const auto& candidate : kept_texture_scan) {
                if (kept_at[candidate.address] >= 4) {
                    continue;
                }
                if (bytes + candidate.size > texture_budget) {
                    break;
                }
                bytes += candidate.size;
                ++kept_at[candidate.address];
                kept_textures.insert(candidate.entry);
            }
            kept_texture_bytes = bytes;
            kept_texture_scan.clear();
            kept_texture_shard = 0;
        }
    }
    // A loaded texture that went idle after the last full walk (SHADGT_NATIVE_KEEP_NEW_IDLE=0: not).
    static const bool keep_new_idle = [] {
        const char* env = std::getenv("SHADGT_NATIVE_KEEP_NEW_IDLE");
        return !(env && env[0] == '0');
    }();
    const auto keep_new_texture = [&](Native::ImageEntry& entry) {
        if (!keep_new_idle || pressure || texture_budget == 0 || !entry.from_cpu || !entry.image) {
            return false;
        }
        const u64 size = std::max<u64>(entry.info.guest_size, 1);
        if (kept_texture_bytes + size > texture_budget || !loaded_texture(entry)) {
            return false;
        }
        kept_texture_bytes += size;
        kept_textures.insert(&entry);
        return true;
    };
    trace.Next(3);
    const auto on_evict = [&](Native::ImageEntry& entry) {
        std::erase_if(kept_texture_scan, [&](const auto& candidate) { return candidate.entry == &entry; });
        if (kept_textures.erase(&entry) != 0) {
            kept_texture_bytes -= std::min<u64>(kept_texture_bytes,
                                                std::max<u64>(entry.info.guest_size, 1));
        }
        retired_watch_ranges.emplace_back(
            VideoCore::PageManager::GetPageAddr(entry.info.guest_address),
            VideoCore::PageManager::GetNextPageAddr(
                entry.info.guest_address + std::max<u64>(entry.info.guest_size, 1) - 1));
        {
            // DIAG-SGT-019: what is evicted (its kept descriptor sets go with it)
            static const bool evict_diag = [] {
                const char* env = std::getenv("SHADGT_DIAG_DESCRIPTOR_REUSE");
                return env && env[0] == '1';
            }();
            if (evict_diag) {
                ++stats.miss_diag_evicted[fmt::format(
                    "{} {}x{} {} mips {} layers {}",
                    !entry.from_cpu ? "target" : entry.sources.empty() ? "texture"
                                                                       : "texture made of targets",
                    entry.info.size.width, entry.info.size.height,
                    vk::to_string(entry.info.pixel_format), entry.info.resources.levels,
                    entry.info.resources.layers)];
                ++stats.miss_diag_evicted_at[fmt::format("{:#x}", entry.info.guest_address)];
            }
        }
        if (entry.kept.load(std::memory_order_relaxed)) {
            u64& bytes = KeptShadowMapImage(entry.info) ? kept_shadow_bytes : kept_bytes; // FIX-GT7-153
            bytes -= std::min<u64>(bytes, std::max<u64>(entry.info.guest_size, 1));
        }
#if !defined(NDEBUG)
        if (Native::WatchedTexture(entry.info.guest_address, entry.info.guest_address + 1)) {
            LOG_WARNING(Render_Vulkan, "FIX-157 watch: {} {:#x} {}x{} layers {} evicted (last "
                        "use frame {}, version {}, frame {})",
                        entry.from_cpu ? "texture" : "target", entry.info.guest_address,
                        entry.info.size.width, entry.info.size.height,
                        entry.info.resources.layers, entry.last_use.load(),
                        entry.write_version.load(), frame);
        }
#endif
        {
            std::scoped_lock lock{views_mutex};
            std::erase(recycle_live, &entry);
            // PERF-SGT-021: a per-frame texture's image and views are kept for the next one
            // of its shape (nothing is destroyed: the kept descriptor sets stay good).
            bool pooled = false;
            if (entry.image && RecycleFrameTextures()) {
                std::scoped_lock recycle_lock{recycle_mutex};
                const u64 image_handle = entry.image->NativeHandle();
                const auto key = recycle_keys.find(image_handle);
                std::vector<ViewRecord> waiting;
                if (const auto kept = recycle_views.find(image_handle); kept != recycle_views.end()) {
                    waiting = std::move(kept->second); // taken from the pool and never viewed
                    recycle_views.erase(kept);
                }
                if (key != recycle_keys.end() && entry.from_cpu && entry.sources.empty() &&
                    recycle_free < 96 && !pressure) { // FIX-SGT-140
                    RecycledImage free{std::move(entry.image), std::move(waiting),
                                       entry.backend_usage, entry.backend_features};
                    if (const auto it = views.find(&entry); it != views.end()) {
                        if (!it->second.empty()) free.records = std::move(it.value());
                        views.erase(it);
                    }
                    recycle_pool[key->second].push_back(std::move(free));
                    ++recycle_free;
                    ++recycle_pooled;
                    pooled = true;
                } else {
                    if (key != recycle_keys.end()) recycle_keys.erase(key);
                    for (auto& record : waiting) {
                        retired_views.emplace_back(tick, std::move(record.view));
                    }
                }
            }
            if (const auto it = views.find(&entry); !pooled && it != views.end()) {
                for (auto& record : it.value()) {
                    retired_views.emplace_back(tick, std::move(record.view));
                }
                views.erase(it);
            }
        }
        held_versions.erase(&entry);
        // PERF-SGT-474: the walk takes longer now: another picture made in this one's place meanwhile
        // would count as kept.
        std::erase_if(kept_texture_scan, [&](const auto& kept) { return kept.entry == &entry; });
        // PERF-SGT-466
        auto& ctx = Ctx();
        for (Stream* list : {&ctx.stream, &ctx.hud_stream, &ctx.hud_black_stream, &ctx.async_stream}) {
            std::erase(list->written.entries, &entry);
            std::erase(list->read.entries, &entry);
            std::erase(list->attach_dirty.entries, &entry);
            std::erase(list->level_run.entries, &entry);
        }
        entry.stream_epochs = {};
        std::erase(writebacks, &entry);
        pending_linear_downloads.erase(&entry);
        std::erase(frame_writebacks, &entry);
        std::erase(dump_entries, &entry);
        for (auto& tiles : shadow_tiles) { // PERF-GT7-734
            if (tiles.color == &entry || tiles.depth == &entry) tiles = {};
        }
        std::erase_if(dump_textures, [&](const auto& sampled) { return sampled.second == &entry; });
        for (auto it = stencil_owners.begin(); it != stencil_owners.end();) {
            auto& owners = it->second;
            owners.erase(std::remove(owners.begin(), owners.end(), &entry), owners.end());
            it = owners.empty() ? stencil_owners.erase(it) : std::next(it);
        }
    };
    // FIX-SGT-158: render targets a new target of another layout replaced at their address. Before
    // the idle eviction below, which could free one of them first (the list names live entries).
    {
        const u32 freed = registry->EvictSuperseded(frame, on_evict);
        static std::atomic<u32> superseded_logged{};
        if (freed != 0) {
            if (const u32 n = superseded_logged++; n < 8 || n % 500 == 0) {
                LOG_INFO(Render_Vulkan,
                         "FIX-SGT-158: {} render targets replaced at their address freed "
                         "(unused 4 frames, not kept two seconds)", freed);
            }
        }
    }
    const u32 evicted = registry->Evict(
        frame - (pressure ? PressureIdleFrames : KeepFrames), on_evict,
        [&](Native::ImageEntry& entry) {
            if (pressure && !entry.from_cpu && // FIX-SGT-140: drawn pictures keep KeepFrames
                entry.last_use.load(std::memory_order_relaxed) >= frame - KeepFrames) {
                return true;
            }
            // PERF-GT7-755: 50 MB were made and filled from game memory each time the map went on: 4 ms in that picture.
            if (!pressure && !entry.from_cpu && entry.image && !entry.reused.load(std::memory_order_relaxed) &&
                Native::ImageRegistry::MapTwin(entry.info) && entry.last_use.load(std::memory_order_relaxed) + 1800 >= frame) {
                return true;
            }
            // PERF-GT7-869: the levels drawn into it are nowhere else.
            if (!pressure && entry.drawn_in_place && entry.from_cpu && entry.image && !entry.reused.load(std::memory_order_relaxed) &&
                entry.last_use.load(std::memory_order_relaxed) + 1800 >= frame) {
                return true;
            }
            return kept_textures.contains(&entry) || keep(entry) || keep_new_texture(entry);
        },
        pressure ? ~u32{0} : 16);
    static std::atomic<u32> evict_logged{};
    if (pressure && evicted != 0 && OutOfMemoryLogDue(evict_logged)) {
        LOG_WARNING(Render_Vulkan, "FIX-SGT-140: {} idle pictures released under memory pressure",
                    evicted);
    }
    if (RecycleFrameTextures()) {
        // PERF-SGT-021: per-frame textures go after a few idle frames, so a handful of
        // images of each shape go round (not one for each of the last 120 frames).
        constexpr u64 RecycleIdleFrames = 1;
        static thread_local std::vector<const Native::ImageEntry*> idle;
        idle.clear();
        {
            std::scoped_lock lock{views_mutex};
            for (const auto* entry : recycle_live) {
                if (entry->last_use.load(std::memory_order_relaxed) + RecycleIdleFrames < frame) {
                    idle.push_back(entry);
                }
            }
        }
        if (!idle.empty()) {
            recycle_early += registry->EvictListed(idle, frame - RecycleIdleFrames, on_evict);
        }
    }
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-356: diagnostics builds only
    if (newly_kept != 0) {
        static std::atomic<u32> logged{};
        if (const u32 n = logged++; n < 20 || n % 100 == 0) {
            LOG_WARNING(Render_Vulkan, "FIX-157: {} pictures the GPU wrote are kept past their idle "
                        "time ({:.1f} MB kept in all)", newly_kept, kept_bytes / 1048576.0);
        }
    }
#endif
}

} // namespace Vulkan
