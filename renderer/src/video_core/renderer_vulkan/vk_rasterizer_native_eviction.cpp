// REFACTOR-SGT-308: NativeRenderer's bind watches and image eviction, moved from vk_rasterizer_native.cpp.
#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"

namespace Vulkan {

namespace {

// FEAT-SGT-079 (free15, SHADGT_RECORDER_B_KEEPS_SECOND_FLIGHT=0 off): the sweep's second flight mark.
bool KeepSecondFlight() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_KEEPS_SECOND_FLIGHT");
        return !(env && env[0] == '0');
    }();
    return on;
}

// FEAT-SGT-079 (free7): draws may run without `mutex` (FREE=3 in force): nothing they may still
// read is freed at once, past KEEPS's cap or under memory pressure alike.
bool KeepFreeOn() {
    return Native::LockTime::FreeConfigured() == 3 &&
           Native::LockTime::g_free_allowed.load(std::memory_order_relaxed);
}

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
                             bool storage, u64 program, bool stamp_sampled) {
    if (stamp_sampled && !storage && !entry.from_cpu && OneOffTrackOn()) {
        // DIAG-GT7-008, PERF-GT7-023: a picture the GPU drew, sampled.
        Native::LockTime::NoteOrdered(Native::LockTime::OrdStamp); // FEAT-SGT-079 (ordered1)
        Native::StampUse(const_cast<Native::ImageEntry&>(entry), frame, 2); // FEAT-SGT-079 (stamps1)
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
    HitReaderCheck(); // FEAT-SGT-079 (HITS): reads the last-use stamps
    if (Native::g_stamp_record.load(std::memory_order_relaxed)) [[unlikely]] { // FEAT-SGT-079 (stamps1): where it runs
        const u32 at = !t_ctx ? 0 : AmdGpu::DrawPipe::JobItem() ? 1 : AmdGpu::DrawPipe::JobNumber() == 0 ? 2 : 3;
        Native::g_stamp_evict_where[at].fetch_add(1, std::memory_order_relaxed);
    }
    TurnStop turn_stop{*this, 6}; // FEAT-SGT-079: before any lock
    DrainBinder(); // FEAT-SGT-022: no set the binder keeps names a view dropped here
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
    ChurnFrame(); // FEAT-SGT-079 (SHADGT_RECORDER_B_CHURN=1): a frame counted; the 10 s lines
    FlushCurrentFrame(); // PERF-GT7-262 (SHADGT_FLUSH_REGION_CURRENT): its checks and 10 s line
    // NAT-108: images not used for two seconds go (GT Sport's scratch pool holds render
    // targets of ever-changing sizes: the UI's blur panels, effects).
    constexpr u64 KeepFrames = 120;
    const u64 tick = r.scheduler.CurrentTick();
    if (KeepsOn()) KeepsFrame(); // FEAT-SGT-079 (KEEPS): views the sequencer let go, and a sweep
    CoolRecyclePool(tick); // FEAT-SGT-079 (free25d)
    {
        const u64 done = r.scheduler.GetWorkSemaphore()->KnownGpuTick();
        while (!retired_views.empty() && MarkFree(retired_views.front().first, done)) {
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
            if (MirrorUsedBefore(mirror, StampIdleMirror(frame, MirrorIdleFrames), Native::StampMirrorIdle)) { // FEAT-SGT-079 (stamps1)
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
                        (!oldest || Native::UseSeen(other, Native::StampOldest) < // FEAT-SGT-079 (stamps1)
                                        Native::UseSeen(*oldest, Native::StampOldest))) {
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
        if ((!volume && Native::UseBefore(entry, entry.made_frame + 60, Native::StampYoung)) || // FEAT-SGT-079 (stamps1)
            kept_bytes + size > KeptBudget || !registry->MemoryUnchanged(entry)) {
            return false;
        }
        entry.kept.store(true, std::memory_order_relaxed);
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
    // PERF-SGT-474: one a frame (a full walk: 64 frames); 3 before (SHADGT_LEAN=0).
    const u32 kept_shards = Common::LeanOn() ? 1 : 3;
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
        Native::LockTime::LeafHold leaf_hold_677{Native::LockTime::LeafViews}; // FEAT-SGT-079 (free26)
        std::scoped_lock recycle_lock{recycle_mutex};
        Native::LockTime::LeafHold leaf_hold_678{Native::LockTime::LeafRecycle}; // FEAT-SGT-079 (free26)
        for (auto& [key, pool] : recycle_pool) {
            for (auto& free : pool) {
                for (auto& record : free.records) {
                    retired_views.emplace_back(ListMark(tick), std::move(record.view));
                    NoteMark(6, tick);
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
                const u64 last_use = Native::UseSeen(entry, Native::StampKeptScan); // FEAT-SGT-079 (stamps1)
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
    // FEAT-SGT-079 (KEEPS, SHADGT_RECORDER_B_KEEPS=1): the pictures taken out below and their
    // views are kept, not freed (KeepImages); under memory pressure they go as before.
    std::vector<std::unique_ptr<Native::ImageEntry>> keep_taken;
    std::vector<vk::UniqueImageView> keep_views;
    u32 keep_pooled = 0;
    // FEAT-SGT-079 (free7): under pressure too while draws run without `mutex` (one may still read
    // a picture taken out here); the sequencer frees them once the jobs taken now are recorded.
    const bool keeping = KeepsOn() && (!pressure || KeepFreeOn());
    const auto retire_view = [&](vk::UniqueImageView&& view) {
        if (keeping) {
            keep_views.push_back(std::move(view));
            return;
        }
        retired_views.emplace_back(ListMark(tick), std::move(view));
        NoteMark(6, tick);
    };
    const auto on_evict = [&](Native::ImageEntry& entry) {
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
        // FEAT-SGT-079 (free25c): an open S7 ticket takes the image (held until the ticket goes, never
        // pooled), before the views and pool locks (the ticket's lock is the entry's sources_mutex).
        const u64 held_handle = entry.image ? entry.image->NativeHandle() : 0;
        const bool held = Native::HoldImageForTicket(entry);
        {
            std::scoped_lock lock{views_mutex};
            Native::LockTime::LeafHold leaf_hold_815{Native::LockTime::LeafViews}; // FEAT-SGT-079 (free26)
            std::erase(recycle_live, &entry);
            if (held && RecycleFrameTextures()) { // its pool books go with it
                std::scoped_lock recycle_lock{recycle_mutex};
                Native::LockTime::LeafHold leaf_hold_818{Native::LockTime::LeafRecycle}; // FEAT-SGT-079 (free26)
                recycle_keys.erase(held_handle);
                if (const auto kept = recycle_views.find(held_handle); kept != recycle_views.end()) {
                    for (auto& record : kept->second) retire_view(std::move(record.view));
                    recycle_views.erase(kept);
                }
            }
            // PERF-SGT-021: a per-frame texture's image and views are kept for the next one
            // of its shape (nothing is destroyed: the kept descriptor sets stay good).
            bool pooled = false;
            if (entry.image && RecycleFrameTextures()) {
                std::scoped_lock recycle_lock{recycle_mutex};
                Native::LockTime::LeafHold leaf_hold_829{Native::LockTime::LeafRecycle}; // FEAT-SGT-079 (free26)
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
                    if (KeepsOn()) free.flight = AmdGpu::DrawPipe::FlightMark(); // FEAT-SGT-079 (free9)
                    if (const auto it = views.find(&entry); it != views.end()) {
                        if (!it->second.empty()) free.records = std::move(it->second);
                        views.erase(it);
                    }
                    recycle_pool[key->second].push_back(std::move(free));
                    ++recycle_free;
                    ++recycle_pooled;
                    pooled = true;
                    keep_pooled += keeping; // FEAT-SGT-079 (KEEPS): its image is not kept
                } else {
                    if (key != recycle_keys.end()) recycle_keys.erase(key);
                    for (auto& record : waiting) {
                        retire_view(std::move(record.view)); // FEAT-SGT-079 (KEEPS): or kept
                    }
                }
            }
            if (const auto it = views.find(&entry); !pooled && it != views.end()) {
                for (auto& record : it->second) {
                    retire_view(std::move(record.view)); // FEAT-SGT-079 (KEEPS): or kept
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
        for (Stream* list : {&ctx.stream, &ctx.hud_stream, &ctx.hud_black_stream}) {
            std::erase(list->written.entries, &entry);
            std::erase(list->read.entries, &entry);
            std::erase(list->attach_dirty.entries, &entry);
        }
        entry.stream_epochs = {};
        EraseQueuedWriteback(&entry); // FEAT-SGT-079: every context's queue
        pending_linear_downloads.erase(&entry);
        std::erase(frame_writebacks, &entry);
        std::erase(dump_entries, &entry);
        std::erase_if(dump_textures, [&](const auto& sampled) { return sampled.second == &entry; });
        std::scoped_lock stencil_lock{stencil_owners_mutex}; // FEAT-SGT-079
        Native::LockTime::LeafHold leaf_hold_872{Native::LockTime::LeafStencilOwners}; // FEAT-SGT-079 (free26)
        for (auto it = stencil_owners.begin(); it != stencil_owners.end();) {
            auto& owners = it->second;
            owners.erase(std::remove(owners.begin(), owners.end(), &entry), owners.end());
            it = owners.empty() ? stencil_owners.erase(it) : std::next(it);
        }
    };
    if (keeping) registry->SetKeepOut(&keep_taken); // FEAT-SGT-079 (KEEPS): to KeepImages below
    u32 keep_went = 0; // FEAT-SGT-079 (KEEPS): pictures the three calls below took out
    // FIX-SGT-158: render targets a new target of another layout replaced at their address. Before
    // the idle eviction below, which could free one of them first (the list names live entries).
    {
        const u32 freed = registry->EvictSuperseded(frame, on_evict);
        keep_went += freed;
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
                !Native::UseBefore(entry, frame - KeepFrames, Native::StampKeepFrames)) { // FEAT-SGT-079 (stamps1)
                return true;
            }
            return kept_textures.contains(&entry) || keep(entry) || keep_new_texture(entry);
        },
        pressure ? ~u32{0} : 16);
    keep_went += evicted;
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
            Native::LockTime::LeafHold leaf_hold_918{Native::LockTime::LeafViews}; // FEAT-SGT-079 (free26)
            for (const auto* entry : recycle_live) {
                if (Native::UseBefore(*entry, Native::StampIdle(frame, RecycleIdleFrames), Native::StampRecycle)) { // FEAT-SGT-079 (stamps1)
                    idle.push_back(entry);
                }
            }
        }
        if (!idle.empty()) {
            const u32 listed = registry->EvictListed(idle, frame - RecycleIdleFrames, on_evict);
            recycle_early += listed;
            keep_went += listed;
        }
    }
    if (KeepsOn()) { // FEAT-SGT-079 (KEEPS)
        registry->SetKeepOut(nullptr);
        KeepImages(std::move(keep_taken), std::move(keep_views), keep_pooled,
                   keeping ? 0 : keep_went);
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

void NativeRenderer::CoolRecyclePool(u64 tick) {
    // FEAT-SGT-079 (free25d): a pooled image is reused once its mark is free; the mark is taken here, ahead of
    // the take that needs it (the sequencer resolves it at its next submits), and only once no job begun before
    // its texture went still records (one of those could still begin a list that binds it).
    if (!life_marks.on.load(std::memory_order_relaxed) || !RecycleFrameTextures()) return;
    std::scoped_lock recycle_lock{recycle_mutex};
    Native::LockTime::LeafHold leaf_hold_cool{Native::LockTime::LeafRecycle}; // FEAT-SGT-079 (free26)
    u64 mark = 0;
    for (auto& [key, pool] : recycle_pool) {
        for (auto& free : pool) {
            if (free.life != 0 || (free.flight != 0 && !AmdGpu::DrawPipe::FlightClear(free.flight))) continue;
            if (mark == 0) mark = ListMark(tick);
            free.life = mark;
        }
    }
}

// FEAT-SGT-079 (KEEPS, SHADGT_RECORDER_B_KEEPS=1, test): see KeepsOn in the header. A thread's
// keeps since its last flush (MirrorErase under the map lock, KeepImages) wait in KeepBook::pending; a flush
// stamps them with the highest job any recorder has taken (read after the unlinks: a job not yet
// taken cannot hold what was unlinked) and sends one marker down the thread's own ring (none: met
// at once). The sequencer, meeting a marker, frees every keep whose marker it met and whose jobs
// up to its stamp are all recorded (the owners' done counts against the jobs each queued before
// the next one, as S12). Stricter than "the jobs below the dropping job": it also waits for jobs
// above the dropper that a recorder had taken before the drop (the ones that could have read the
// object out of turn). EvictImages' frame sweep frees what is due when no marker comes (counted
// apart). Freed: a mirror's buffer and a picture's image, views and write-back buffers go to the
// device as before (freed once the GPU is done); the shell stays 2 s with keep_state 2.
namespace {

using KeepPipe = AmdGpu::DrawPipe;
using KeepClock = std::chrono::steady_clock;

struct KeepCounts {
    using C = std::atomic<u64>;
    C kept_m, kept_m_bytes, kept_i, kept_i_bytes, kept_views, pooled, bypassed, cap_m, cap_i;
    C flushes, marked, no_ring, freed_seq_m, freed_seq_i, freed_off_m, freed_off_i, freed_close;
    C unrecorded, no_witness, touched_kept, touched_released, longest_us, longest_jobs;
    C peak_m, peak_i, recorder_ns, sequencer_ns, off_ns, no_books, shells_only;
    C flight_waits; ///< free9: sweeps that kept a due item for a job begun before its flush
    C due_flight_waits; ///< free15: sweeps that kept a due item for a job running when it fell due
    C released_binds; ///< free9: MirrorBuffer met a released mirror (no buffer): read in place
    C shells_kept_m; ///< free19: mirror shells kept for the run instead of freed after 2 s (KeepMirrorShells)
};
KeepCounts g_keep; // static: zero
std::atomic<u64> g_keep_m_now{0}, g_keep_i_now{0}; ///< bytes kept now, mirrors and pictures

void KeepAdd(std::atomic<u64>& c, u64 n = 1) {
    c.fetch_add(n, std::memory_order_relaxed);
}
void KeepMax(std::atomic<u64>& c, u64 v) {
    for (u64 old = c.load(std::memory_order_relaxed);
         v > old && !c.compare_exchange_weak(old, v, std::memory_order_relaxed);) {
    }
}
u64 KeepNs(KeepClock::time_point from) {
    return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(KeepClock::now() - from).count());
}
/// SHADGT_RECORDER_B_KEEPS_MB (default 1024): above this many bytes kept, a drop frees as before
/// (counted; expected 0).
u64 KeepCap() {
    static const u64 cap = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_KEEPS_MB");
        return (env && *env ? std::strtoull(env, nullptr, 10) : u64{1024}) << 20;
    }();
    return cap;
}
/// 0: every job up to `stamp` is recorded; 1: one is not; 2: not yet known (no job after the
/// stamp taken yet, so the books of the next job may not be written); 3: no job books are kept
/// (SHADGT_RECORDER_B_NUMBERS off): the stamp cannot be checked.
u32 KeepLower(u64 stamp) {
    if (stamp == 0) {
        return 0;
    }
    if (!KeepPipe::JobBooksOn()) {
        return 3;
    }
    const u64 taken = KeepPipe::JobsTaken();
    if (taken <= stamp) {
        return 2; // a job after it taken means the next one was queued, with its books
    }
    if (taken - stamp >= KeepPipe::JobBooksWindow() / 2) {
        return 0; // old enough to be done (as S12)
    }
    const u64 next = stamp + 1;
    u64 sum = 0;
    bool all = true;
    for (u32 o = 0; o < KeepPipe::OwnerCount(); ++o) {
        const u64 before = KeepPipe::OwnerJobsBefore(o, next);
        sum += before;
        all &= KeepPipe::OwnerJobsDone(o) >= before;
    }
    return sum != stamp ? 2 : all ? 0 : 1;
}
} // namespace

struct NativeRenderer::KeepBook {
    using MirrorNode = std::map<VAddr, Mirror>::node_type;
    struct Item {
        u64 stamp = 0, batch = 0, m_bytes = 0, i_bytes = 0;
        u64 flight = 0; ///< FEAT-SGT-079 (free9): DrawPipe::FlightMark() at the flush
        u64 due_flight = 0; ///< FEAT-SGT-079 (free15): DrawPipe::FlightMark() when it first fell due
        bool met = false, witness_late = false, no_books = false;
        KeepClock::time_point at{};
        std::vector<MirrorNode> mirrors;
        std::vector<std::unique_ptr<Native::ImageEntry>> images;
        std::vector<vk::UniqueImageView> views;
        bool Empty() const {
            return mirrors.empty() && images.empty() && views.empty();
        }
    };
    struct Shell {
        KeepClock::time_point at{};
        std::vector<MirrorNode> mirrors;
        std::vector<std::unique_ptr<Native::ImageEntry>> images;
    };
    std::mutex mutex; ///< a leaf: guards the three below
    std::deque<Item> items;
    std::deque<Shell> shells;
    /// FEAT-SGT-079 (free19): mirror shells kept for the run (KeepMirrorShells); never freed before close.
    std::vector<MirrorNode> mirror_shells;
    std::vector<vk::UniqueImageView> views_back; ///< freed views, for retired_views (recorder)
    std::atomic<u64> batches{0};
    std::atomic<u64> count{0}; ///< items.size(), read with no lock (the per-submit sweep)
    bool closed = false;
    static thread_local Item pending; ///< this thread's keeps since its last flush

    static KeepBook& Of(NativeRenderer& n) {
        return *n.keep_book; // made by the constructor (KeepsStart)
    }
    /// The sequencer met batch `batch`'s marker.
    void Met(u64 batch) {
        const auto from = KeepClock::now();
        {
            std::scoped_lock lock{mutex};
            for (auto& item : items) {
                if (item.batch == batch) item.met = true;
            }
        }
        Sweep(0);
        KeepAdd(g_keep.sequencer_ns, KeepNs(from));
    }
    /// Frees what is due. who: 0 the sequencer, 1 the frame sweep, 2 closing (everything).
    void Sweep(u32 who) {
        const auto now = KeepClock::now();
        std::vector<Item> going;
        std::deque<Shell> old_shells;
        {
            std::scoped_lock lock{mutex};
            for (auto it = items.begin(); it != items.end();) {
                bool due = who == 2;
                if (!due && it->met) {
                    const u32 lower = KeepLower(it->stamp);
                    if (lower == 0 || lower == 3) {
                        due = true; // 3: no books, freed once met (counted)
                        it->no_books = lower == 3;
                    } else if (lower == 2 && now - it->at >= std::chrono::seconds{1}) {
                        due = true; // the books cannot say for a second: freed (must be 0)
                        it->witness_late = true;
                    }
                }
                // FEAT-SGT-079 (free9): and no job begun before the flush still runs (one may hold a
                // pointer to it, read before the drop; counted while it holds an item back).
                if (due && who != 2 && !KeepPipe::FlightClear(it->flight)) {
                    due = false;
                    KeepAdd(g_keep.flight_waits);
                }
                // FEAT-SGT-079 (free15): and no job running when it fell due still runs. free14 at FREE=2 with
                // turns dropped crashed in MirrorBuffer reading a mirror's buffer after this sweep reset it: the
                // draw had passed its released() check (buffer set) and read it again after MirrorStamp. Its job
                // began after the flush, so the flush's mark did not hold the item back. A second mark, taken
                // when the item is first due, holds it until every job running then has ended (counted).
                if (due && who != 2 && KeepSecondFlight()) {
                    if (it->due_flight == 0) {
                        it->due_flight = KeepPipe::FlightMark();
                        due = false;
                        KeepAdd(g_keep.due_flight_waits);
                    } else if (!KeepPipe::FlightClear(it->due_flight)) {
                        due = false;
                        KeepAdd(g_keep.due_flight_waits);
                    }
                }
                if (!due) {
                    ++it;
                    continue;
                }
                going.push_back(std::move(*it));
                it = items.erase(it);
            }
            count.store(items.size(), std::memory_order_relaxed);
            while (!shells.empty() && (who == 2 || now - shells.front().at >= std::chrono::seconds{2})) {
                // FEAT-SGT-079 (free19): a mirror's shell is not freed by time. free18 at FREE=3 crashed in
                // MirrorBuffer reading a mirror shell freed after its 2 s (132 binds in one 10 s window met a
                // released mirror, a source of stale mirror pointers no job bound covers yet): its node now
                // stays for the run (a few hundred bytes each, counted), the pictures' shells go as before.
                if (who != 2 && KeepMirrorShells()) {
                    for (auto& node : shells.front().mirrors) mirror_shells.push_back(std::move(node));
                    KeepAdd(g_keep.shells_kept_m, shells.front().mirrors.size());
                    shells.front().mirrors.clear();
                }
                old_shells.push_back(std::move(shells.front()));
                shells.pop_front();
            }
            if (who == 2) mirror_shells.clear();
        }
        if (going.empty()) {
            return; // old_shells: no video memory left in them
        }
        const u64 taken = KeepPipe::JobsTaken();
        std::vector<vk::UniqueImageView> views;
        Shell shell{now, {}, {}};
        for (auto& item : going) {
            for (auto& node : item.mirrors) {
                Mirror& mirror = node.mapped();
                mirror.buffer.reset(); // the device frees it once the GPU is done
                mirror.dirty_pages = {};
                mirror.hashes = {};
                std::atomic_ref<u8>{mirror.keep_state}.store(2, std::memory_order_release);
                shell.mirrors.push_back(std::move(node));
            }
            for (auto& entry : item.images) {
                entry->ReleaseForKeep();
                shell.images.push_back(std::move(entry));
            }
            for (auto& view : item.views) views.push_back(std::move(view));
            // Checked again from the job books where it is freed (must be 0 but when closing).
            if (who != 2 && !item.witness_late && KeepLower(item.stamp) == 1) KeepAdd(g_keep.unrecorded);
            if (item.witness_late) KeepAdd(g_keep.no_witness);
            if (item.no_books) KeepAdd(g_keep.no_books);
            g_keep_m_now.fetch_sub(item.m_bytes, std::memory_order_relaxed);
            g_keep_i_now.fetch_sub(item.i_bytes, std::memory_order_relaxed);
            const u64 m = item.mirrors.size(), i = item.images.size();
            if (who == 0) {
                KeepAdd(g_keep.freed_seq_m, m);
                KeepAdd(g_keep.freed_seq_i, i);
            } else if (who == 1) {
                KeepAdd(g_keep.freed_off_m, m);
                KeepAdd(g_keep.freed_off_i, i);
            } else {
                KeepAdd(g_keep.freed_close, m + i);
            }
            KeepMax(g_keep.longest_us, u64(std::chrono::duration_cast<std::chrono::microseconds>(
                                               now - item.at).count()));
            if (item.stamp != 0 && taken > item.stamp) KeepMax(g_keep.longest_jobs, taken - item.stamp);
        }
        std::scoped_lock lock{mutex};
        for (auto& view : views) views_back.push_back(std::move(view));
        if (who != 2) shells.push_back(std::move(shell));
    }
};

thread_local NativeRenderer::KeepBook::Item NativeRenderer::KeepBook::pending;

bool NativeRenderer::KeepMirrorShells() {
    // FEAT-SGT-079 (free19): on at a configured FREE of 2 or 3; SHADGT_RECORDER_B_KEEP_MIRROR_SHELLS=0 off (freed
    // after 2 s, as free18).
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_KEEP_MIRROR_SHELLS");
        return BookKept() && !(env && env[0] == '0');
    }();
    return on;
}

bool NativeRenderer::KeepsOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RECORDER_B_KEEPS");
        return env && env[0] == '1';
    }();
    return on;
}

std::map<VAddr, NativeRenderer::Mirror>::iterator NativeRenderer::MirrorErase(
    std::map<VAddr, Mirror>::iterator it) {
    Native::LockTime::NoteOrdered(Native::LockTime::OrdMirror); // FEAT-SGT-079 (ordered1)
    if (it->second.buffer) { // FEAT-SGT-079 (free14): the handle check's unlink
        Native::DeadHandles::Retiring(it->second.buffer->NativeHandle(), Native::DeadHandles::DeadBuffer,
                                      KeepsOn() ? "a mirror dropped (KEEPS: kept, then freed)" : "a mirror dropped",
                                      it->second.begin, it->second.end);
    }
    if (!KeepsOn()) [[likely]] {
        return mirrors.erase(it);
    }
    const auto from = KeepClock::now();
    const u64 bytes = it->second.end - it->second.begin;
    if (g_keep_m_now.load(std::memory_order_relaxed) + g_keep_i_now.load(std::memory_order_relaxed) +
            bytes > KeepCap()) {
        KeepAdd(g_keep.cap_m);
        // FEAT-SGT-079 (free7): not while draws run without `mutex` (one may still read it): kept
        // past the cap (counted as over it all the same).
        if (!KeepFreeOn()) return mirrors.erase(it); // freed as before
    }
    const auto next = std::next(it);
    auto node = mirrors.extract(it);
    node.mapped().dropped_job = ClearedMetaJob(); // FEAT-SGT-079 (free19): for the released-bind log
    std::atomic_ref<u8>{node.mapped().keep_state}.store(1, std::memory_order_release);
    KeepBook::pending.mirrors.push_back(std::move(node));
    KeepBook::pending.m_bytes += bytes;
    KeepAdd(g_keep.kept_m);
    KeepAdd(g_keep.kept_m_bytes, bytes);
    KeepMax(g_keep.peak_m, g_keep_m_now.fetch_add(bytes, std::memory_order_relaxed) + bytes);
    KeepAdd(g_keep.recorder_ns, KeepNs(from));
    return next;
}

void NativeRenderer::KeepImages(std::vector<std::unique_ptr<Native::ImageEntry>>&& entries,
                                std::vector<vk::UniqueImageView>&& views, u32 pooled,
                                u32 bypassed) {
    const auto from = KeepClock::now();
    KeepAdd(g_keep.pooled, pooled);
    KeepAdd(g_keep.bypassed, bypassed);
    for (auto& entry : entries) {
        // A shell whose image went to the recycle pool holds no picture's video memory.
        const bool shell = !entry->image;
        const u64 bytes = shell ? 0 : std::max<u64>(entry->info.guest_size, 1);
        if (shell) KeepAdd(g_keep.shells_only);
        if (g_keep_m_now.load(std::memory_order_relaxed) +
                g_keep_i_now.load(std::memory_order_relaxed) + bytes > KeepCap()) {
            KeepAdd(g_keep.cap_i);
            if (!KeepFreeOn()) { // FEAT-SGT-079 (free7): kept past the cap while draws run free
                entry.reset(); // freed as before
                continue;
            }
        }
        entry->keep_state.store(1, std::memory_order_release);
        KeepBook::pending.i_bytes += bytes;
        KeepAdd(g_keep.kept_i);
        KeepAdd(g_keep.kept_i_bytes, bytes);
        KeepMax(g_keep.peak_i, g_keep_i_now.fetch_add(bytes, std::memory_order_relaxed) + bytes);
        KeepBook::pending.images.push_back(std::move(entry));
    }
    KeepAdd(g_keep.kept_views, views.size());
    for (auto& view : views) KeepBook::pending.views.push_back(std::move(view));
    KeepAdd(g_keep.recorder_ns, KeepNs(from));
    KeepsFlush();
}

void NativeRenderer::KeepsFlush() {
    if (KeepBook::pending.Empty()) {
        return;
    }
    const auto from = KeepClock::now();
    KeepBook& book = KeepBook::Of(*this);
    KeepBook::Item item = std::move(KeepBook::pending);
    KeepBook::pending = {};
    item.stamp = std::max(KeepPipe::JobsTaken(), KeepPipe::JobNumber()); // after the unlinks
    item.flight = KeepPipe::FlightMark(); // FEAT-SGT-079 (free9)
    item.batch = book.batches.fetch_add(1, std::memory_order_relaxed) + 1;
    item.at = from;
    Stream* const s = t_ctx ? &t_ctx->stream : nullptr;
    CommandRing* const ring = s && s->list ? s->cmd.Ring() : nullptr;
    const bool own = IsOwnRing(ring); // as MapEmit decides
    item.met = !own;
    KeepAdd(g_keep.flushes);
    KeepAdd(own ? g_keep.marked : g_keep.no_ring);
    const u64 batch = item.batch;
    {
        std::scoped_lock lock{book.mutex};
        if (book.closed) {
            g_keep_m_now.fetch_sub(item.m_bytes, std::memory_order_relaxed);
            g_keep_i_now.fetch_sub(item.i_bytes, std::memory_order_relaxed);
            return; // closing: freed here, as before
        }
        book.items.push_back(std::move(item));
        book.count.store(book.items.size(), std::memory_order_relaxed);
    }
    if (own) {
        const u64 before = ring->Recorded();
        ring->RecordMarker([keep = keep_book, batch](Scheduler&) { keep->Met(batch); });
        // PERF-SGT-447: a marker is no command; a full barrier right before it is still the last.
        if (s->full_barrier_ring == ring && s->full_barrier_mark == before) {
            s->full_barrier_mark = ring->Recorded();
        }
    }
    KeepAdd(g_keep.recorder_ns, KeepNs(from));
}

void NativeRenderer::KeepsFrame() {
    KeepsFlush();
    if (!keep_book) {
        ReportKeeps();
        return;
    }
    const auto from = KeepClock::now();
    KeepBook& book = *keep_book;
    book.Sweep(1); // what no marker freed (no own ring, or due after its marker)
    std::vector<vk::UniqueImageView> back;
    {
        std::scoped_lock lock{book.mutex};
        back.swap(book.views_back);
    }
    const u64 tick = r.scheduler.CurrentTick();
    for (auto& view : back) {
        retired_views.emplace_back(ListMark(tick), std::move(view)); // freed once the GPU is done
        NoteMark(6, tick);
    }
    KeepAdd(g_keep.off_ns, KeepNs(from));
    ReportKeeps();
}

void NativeRenderer::KeepsStart() {
    keep_book = std::make_shared<KeepBook>();
}

void NativeRenderer::KeepsSequencerSweep() {
    if (!keep_book || keep_book->count.load(std::memory_order_relaxed) == 0) {
        return;
    }
    const auto from = KeepClock::now();
    keep_book->Sweep(0);
    KeepAdd(g_keep.sequencer_ns, KeepNs(from));
}

void NativeRenderer::KeepsClose() {
    KeepsFlush();
    if (!keep_book) {
        return;
    }
    KeepBook& book = *keep_book;
    book.Sweep(2);
    std::vector<vk::UniqueImageView> back;
    {
        std::scoped_lock lock{book.mutex};
        book.closed = true;
        back.swap(book.views_back);
    }
    const u64 tick = r.scheduler.CurrentTick();
    for (auto& view : back) {
        retired_views.emplace_back(ListMark(tick), std::move(view));
        NoteMark(6, tick);
    }
}

void NativeRenderer::KeepTouch(const Native::ImageEntry& entry) {
    const u8 state = entry.keep_state.load(std::memory_order_acquire);
    if (state == 1) KeepAdd(g_keep.touched_kept);
    if (state == 2) KeepAdd(g_keep.touched_released);
}

void NativeRenderer::KeepReleasedBind() {
    KeepAdd(g_keep.released_binds); // FEAT-SGT-079 (free9)
}

void NativeRenderer::KeepTouchMirror(const Mirror& mirror) {
    const u8 state = std::atomic_ref<u8>{const_cast<u8&>(mirror.keep_state)}.load(
        std::memory_order_acquire);
    if (state == 1) KeepAdd(g_keep.touched_kept);
    if (state == 2) KeepAdd(g_keep.touched_released);
}

void NativeRenderer::ReportKeeps() {
    static KeepClock::time_point since{};
    const auto now = KeepClock::now();
    if (since == KeepClock::time_point{}) {
        since = now;
        return;
    }
    if (now - since < std::chrono::seconds{10}) {
        return;
    }
    since = now;
    u64 items = 0, old = 0, oldest_ms = 0, shells = 0;
    if (keep_book) {
        std::scoped_lock lock{keep_book->mutex};
        items = keep_book->items.size();
        shells = keep_book->shells.size();
        for (const auto& item : keep_book->items) {
            const u64 ms = u64(std::chrono::duration_cast<std::chrono::milliseconds>(now - item.at).count());
            oldest_ms = std::max(oldest_ms, ms);
            if (ms >= 10000) ++old;
        }
    }
    const auto take = [](std::atomic<u64>& c) { return c.exchange(0, std::memory_order_relaxed); };
    const u64 m_now = g_keep_m_now.load(std::memory_order_relaxed);
    const u64 i_now = g_keep_i_now.load(std::memory_order_relaxed);
    const u64 peak_m = g_keep.peak_m.exchange(m_now, std::memory_order_relaxed);
    const u64 peak_i = g_keep.peak_i.exchange(i_now, std::memory_order_relaxed);
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-079 (KEEPS) in 10 s (mirrors and pictures taken out kept until the "
                "sequencer met their marker and every job up to their stamp is recorded): kept "
                "mirrors {} ({:.1f} MB), pictures {} ({:.1f} MB guest size), views {}; pictures "
                "whose image went to the recycle pool (shell kept, 0 bytes) {} ({} shells kept), freed as before under memory "
                "pressure {}, over the cap (freed as before; expected 0) mirrors {} pictures {}; "
                "flushes {}: marked on an own ring {}, no own ring (met at once) {}; freed by the "
                "sequencer mirrors {} pictures {}, by the frame sweep mirrors {} pictures {}, at close "
                "{}, freed once met with no job books (SHADGT_RECORDER_B_NUMBERS off: stamp unchecked) {}; longest kept {} us, {} jobs; peak kept mirrors {:.1f} MB, pictures {:.1f} MB "
                "(now {:.1f} + {:.1f} MB); checks (must be 0): freed with a job up to the stamp "
                "unrecorded {} (a guard: the books that gated it, read again), freed after waiting 1 s for a job above the stamp {} (a stall of over 1 s at a load also counts), hits on a "
                "released (freed) object {}, kept 10 s or more {} (oldest {} ms, now {} keeps, {} "
                "shells); hits on a kept (dropped) object {} (0 in turn); recorders {} us, sequencer "
                "{} us, frame sweep {} us | free9: due items held for a job begun before their flush {}, "
                "binds that met a released mirror (read in place; must be 0) {} | free15: due items held for a job "
                "running when they fell due {} | free19: mirror shells kept for the run {} (KeepMirrorShells)",
                take(g_keep.kept_m), take(g_keep.kept_m_bytes) / 1048576.0, take(g_keep.kept_i),
                take(g_keep.kept_i_bytes) / 1048576.0, take(g_keep.kept_views), take(g_keep.pooled), take(g_keep.shells_only),
                take(g_keep.bypassed), take(g_keep.cap_m), take(g_keep.cap_i), take(g_keep.flushes),
                take(g_keep.marked), take(g_keep.no_ring), take(g_keep.freed_seq_m),
                take(g_keep.freed_seq_i), take(g_keep.freed_off_m), take(g_keep.freed_off_i),
                take(g_keep.freed_close), take(g_keep.no_books), take(g_keep.longest_us), take(g_keep.longest_jobs),
                peak_m / 1048576.0, peak_i / 1048576.0, m_now / 1048576.0, i_now / 1048576.0,
                take(g_keep.unrecorded), take(g_keep.no_witness), take(g_keep.touched_released), old,
                oldest_ms, items, shells, take(g_keep.touched_kept), take(g_keep.recorder_ns) / 1000,
                take(g_keep.sequencer_ns) / 1000, take(g_keep.off_ns) / 1000, take(g_keep.flight_waits),
                take(g_keep.released_binds), take(g_keep.due_flight_waits), g_keep.shells_kept_m.load());
}

} // namespace Vulkan
