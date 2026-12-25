// REFACTOR-SGT-308: NativeRenderer's barriers between runs, write versions and source refreshes, moved from vk_rasterizer_native.cpp.
#include "common/read_once.h"
#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"
#include "video_core/renderer_vulkan/cube_in_place.h"
#include "video_core/renderer_vulkan/corner_in_place.h"
#include "video_core/renderer_vulkan/level_in_place.h"
#include "ryty_gpu/ryty_vr.h"
#include "ryty_gpu/ryty_vr_ab.h"

namespace Vulkan {


static bool PlanDirectLinearDownload(const Native::ImageEntry& entry,
    const std::vector<VideoCore::DirectMemory::LeasedPart>& imports,
    std::vector<Native::LinearDownloadCopy>& copies) {
    const auto& info = entry.info;
    // These formats have the same byte layout as the guest's 8_8_8_8 data.
    // Other format remaps need an independent byte-representation proof.
    const bool byte_exact = info.pixel_format == vk::Format::eR8G8B8A8Unorm ||
        info.pixel_format == vk::Format::eR8G8B8A8Snorm ||
        info.pixel_format == vk::Format::eR8G8B8A8Uint ||
        info.pixel_format == vk::Format::eR8G8B8A8Sint ||
        info.pixel_format == vk::Format::eR8G8B8A8Srgb;
    if (!entry.image) return false;
    const auto& desc = entry.image->Desc();
    if (info.props.is_tiled || info.props.is_bgr_packed_float || info.props.is_depth ||
        info.props.is_block || info.props.is_volume || info.num_samples != 1 ||
        !byte_exact ||
        desc.format != Native::Rhi::FormatFromVk(u32(info.pixel_format)) ||
        !Native::LinearImageShapeMatches(
            {info.size.width, info.size.height, info.size.depth, info.resources.levels,
             info.resources.layers, info.num_samples},
            {desc.width, desc.height, desc.depth, desc.mips, desc.layers, desc.samples},
            desc.dim == Native::Rhi::ImageDim::D2) ||
        vk::blockSize(info.pixel_format) != info.num_bits / 8 ||
        info.num_bits == 0 || info.num_bits % 8 || info.size.depth != 1 ||
        !info.resources.levels || info.resources.levels > VideoCore::MAX_MIPS ||
        !info.resources.layers) return false;
    std::vector<Native::LinearDownloadPart> parts;
    std::vector<Native::LinearDownloadMip> mips;
    parts.reserve(imports.size()); mips.reserve(info.resources.levels);
    for (const auto& p : imports) parts.push_back({p.range_offset, p.size, p.view_offset, p.view_size});
    for (u32 m = 0; m < info.resources.levels; ++m) {
        const auto& layout = info.mips_layout[m];
        mips.push_back({layout.offset, layout.pitch, layout.height,
            std::max(info.size.width >> m, 1u), std::max(info.size.height >> m, 1u),
            info.resources.layers});
    }
    return Native::PlanLinearImageDownload(mips, parts, info.guest_size, info.num_bits / 8, copies);
}

// PERF-GT7-043: dispatches in a row of a listed program run without a barrier between them when
// none of them writes buffers and none samples or stores a picture over memory another touched.
// GT7's probe filter 0x490b6362 runs ~8 such dispatches at a time, each of a few groups: without
// the barriers it takes 3.8 times less GPU time. A listed program must store into its images
// without loading from them, and must not store the same texels twice in a run: their order is no
// longer defined. SHADGT_NATIVE_OVERLAP_PROGRAMS=<hex>[,...] sets the list (empty: none).
// PERF-GT7-136 (SHADGT_NATIVE_INDEPENDENT_RUNS=0: listed programs only, as before): any other
// program's run goes on the same way when its shader writes no buffer and reads no memory raw
// (uses_dma), the dispatch stores pictures, and none of them meets a picture an earlier dispatch of
// the run stored or read, nor does a picture it reads meet one the run stored. GT Sport's two
// reflection-probe filters, cs 0x5e8f5cf7 (54 dispatches a frame) and cs 0xd0af5a54 (48), are runs
// like that: each dispatch reads one shared source and stores a picture of its own, and with a
// barrier between every two of them they took 40% of the GPU's time at Northern Isle; without
// them the GPU worked ~35% less a frame and the race held 60 fps (Nsight GPU trace and one race of
// 2026-11-16, RTX 4070 only). Listed programs keep the rule above: GT7's 0x490b6362 may store
// other parts of the same picture in a run, which the check of stored pictures would stop.
bool NativeRenderer::RunNeedsBarrier(const Stream& s, const DrawBindings& b, const Shader::Info& cs,
                                     bool recorded, std::optional<u64> texel) const {
    // PERF-SGT-245: no barrier between two dispatches of one guest queue when the game sent
    // nothing that orders work between them (AmdGpu::GuestDispatch) and the renderer recorded
    // nothing of its own since the first: the PS4 may run such dispatches at once, so the game does
    // not depend on their order. GT7 sends about half its dispatches like that; the barrier before
    // each was most of the GPU's wait-for-idle time (Tokyo replay, broadcast cameras: frame time
    // -5.2%, frames over 25 ms -45%, in-run A/B). On in GT7; GT Sport is not checked yet.
    // SHADGT_GUEST_SYNC_BARRIERS=1: on in every game; 0: off.
    static const bool guest_sync = [] {
        const char* env = std::getenv("SHADGT_GUEST_SYNC_BARRIERS");
        if (env && env[0] == '0') return false;
        if (env && env[0] == '1') return true;
        return Common::IsGt7();
    }();
    if (const auto& guest = AmdGpu::t_guest_dispatch;
        guest_sync && guest.unsynced && guest.queue != ~0u && guest.queue == s.run_queue &&
        s.run_commands == s.commands && s.run_serial == s.resource_recording_serial && !recorded &&
        writebacks.empty() && !s.buffers_written.foreign && s.attach_dirty.entries.empty()) {
        return false;
    }
    const u64 program = cs.pgm_hash;
    static const std::vector<u64> listed = [] {
        std::vector<u64> list;
        const char* env = std::getenv("SHADGT_NATIVE_OVERLAP_PROGRAMS");
        for (const char* at = env ? env : "490b6362"; *at;) {
            char* end = nullptr;
            const u64 value = std::strtoull(at, &end, 16);
            if (end == at) {
                break;
            }
            list.push_back(value);
            at = *end == ',' ? end + 1 : end;
        }
        return list;
    }();
#if !defined(NDEBUG)
    // DIAG-GTS-452: for listed programs, which condition keeps the barrier.
    if (std::ranges::find(listed, program) != listed.end()) {
        std::scoped_lock lock{g_barrier_stats_mutex};
        const auto note = [&](u32 bit, bool bad) {
            if (bad) ++g_run_barrier_reasons[bit];
        };
        note(0, s.run_program != program);
        note(1, s.run_commands != s.commands);
        note(2, s.buffers_written.foreign);
        note(3, recorded);
        note(4, !writebacks.empty());
        note(5, b.writes_buffers);
        note(6, !s.attach_dirty.entries.empty());
        ++g_run_barrier_reasons[7]; // listed dispatches seen
    }
#endif
    static const bool independent_runs = [] {
        const char* env = std::getenv("SHADGT_NATIVE_INDEPENDENT_RUNS");
        return !(env && env[0] == '0');
    }();
    const bool is_listed = std::ranges::find(listed, program) != listed.end();
    const bool independent = independent_runs && !is_listed && !texel && !cs.uses_dma &&
                             !b.stored.empty(); // PERF-GT7-136
    if ((!is_listed && !texel && !independent) ||
        s.run_program != program || s.run_commands != s.commands || s.buffers_written.foreign ||
        recorded || !writebacks.empty() || b.writes_buffers || !s.attach_dirty.entries.empty()) {
        return true;
    }
    const auto meets = [](const std::vector<const Native::ImageEntry*>& pictures,
                          const Native::ImageEntry* entry) {
        return std::ranges::any_of(pictures, [&](const Native::ImageEntry* picture) {
            return picture && entry->info.guest_address < picture->info.guest_address +
                                                              picture->info.guest_size &&
                   picture->info.guest_address < entry->info.guest_address + entry->info.guest_size;
        });
    };
    if (independent) {
        // PERF-GT7-136: an unlisted program's dispatches may not store over each other: their
        // order would no longer be defined.
        for (const auto* entry : b.stored) {
            if (entry && meets(s.written.entries, entry)) {
                return true; // writes what the run wrote
            }
        }
    }
    // PERF-GT7-057: a same-texel program (SameTexelKey) may read the picture it stores where the
    // run wrote it, if the run hasn't stored that mip and layer since its last barrier: each of
    // its dispatches reads only the texels it then stores. FIX-GT7-080: the key says no other of
    // its pictures meets the stored one, so the sampled picture let through below is the one the
    // code reads at the texel it stores. FIX-GT7-081: not after a dispatch of the run stored
    // without a key. FIX-GT7-087: nor onto a picture the run sampled elsewhere.
    const Native::ImageEntry* self = texel && b.stored.size() == 1 ? b.stored[0] : nullptr;
    const auto same_picture = [&](const Native::ImageEntry* entry) {
        return self && entry && entry->info.guest_address == self->info.guest_address &&
               entry->info.guest_size == self->info.guest_size;
    };
    const bool texel_new =
        self && s.run_texels.IsNew(self->info.guest_address, self->info.guest_size, *texel);
    // The pictures of a list that meet an entry, but for the picture this dispatch stores.
    const auto meets_other = [&](const std::vector<const Native::ImageEntry*>& pictures,
                                 const Native::ImageEntry* entry) {
        return std::ranges::any_of(pictures, [&](const Native::ImageEntry* picture) {
            return picture && !same_picture(picture) &&
                   entry->info.guest_address <
                       picture->info.guest_address + picture->info.guest_size &&
                   picture->info.guest_address < entry->info.guest_address + entry->info.guest_size;
        });
    };
    for (const auto* entry : b.sampled) {
        if (entry && meets(s.written.entries, entry) &&
            !(texel_new && same_picture(entry) && !meets_other(s.written.entries, entry))) {
            return true; // reads what the run wrote
        }
    }
    for (const auto* entry : b.stored) {
        if (entry && meets(s.read.entries, entry) &&
            !(texel_new && same_picture(entry) && !meets_other(s.read.entries, entry))) {
            return true; // writes what the run read
        }
    }
    return false;
}

// PERF-GT7-057 (SHADGT_NATIVE_SAME_TEXEL=0 turns it off): programs that read a picture they store
// only at the texel they store, at the mip and layer words of their user data name. GT7's probe
// filter 0xa8d4b6cd took 30-40% of the GPU's time in races: one run per probe cube, a dispatch per
// mip [65] and face [66] (layer face + 6 * probe [67]), 42 or 48 of them, each reading cs_img3
// with texelFetch at the texel it then stores into cs_img4[mip] (its decompiled code, all four
// variants), and sampling cs_img0 to 2 with textureLod at other coordinates, pictures the run
// doesn't write. Each waited for the one before at a global barrier, with 1 to 256 groups of 8x8
// threads on the whole GPU.
// FIX-GT7-080: the key is the level and layer the two views reach in the picture (Native::
// SameTexelKey), from the pictures and views bound to the fetched and stored descriptors, which the
// list names; any other descriptor that meets the stored picture keeps the barrier.

bool NativeRenderer::NeedsBarrierFor(const DrawBindings& b) const {
    const Stream& s = Ctx().stream;
    if (s.buffers_written || writebacks_due) {
        return true;
    }
    for (const auto* entry : b.sampled) {
        if (s.written.Contains(entry, s.hud)) {
            return true;
        }
    }
    for (const auto* entry : b.stored) {
        if (s.written.Contains(entry, s.hud)) {
            return true;
        }
    }
    return false;
}

void NativeRenderer::Written(const Native::ImageEntry* entry, u64 at) {
    WrittenSubresources(entry, at, nullptr);
}

void NativeRenderer::WrittenRange(const Native::ImageEntry* entry, const DrawnRange& range) {
    WrittenSubresources(entry, 0, &range);
}

bool NativeRenderer::SubVersionsOn() {
    static constinit Common::ReadOnce<bool> on_once;
    const bool on = on_once([] {
        const char* env = std::getenv("SHADGT_NATIVE_SUB_VERSIONS"); // FIX-208 off: =0
        return !(env && env[0] == '0');
    });
    return on;
}

u64 NativeRenderer::SubVersion(Native::ImageEntry& entry, u32 mip, u32 layer) {
    const u64 whole = entry.write_version.load(std::memory_order_relaxed);
    if (!SubVersionsOn()) {
        return whole;
    }
    std::scoped_lock lock{entry.sources_mutex};
    const u32 layers = std::max<u32>(entry.info.resources.layers, 1);
    const size_t at = size_t(mip) * layers + layer;
    if (entry.sub_versions.empty() || layer >= layers || at >= entry.sub_versions.size()) {
        return whole;
    }
    return entry.sub_versions[at];
}

void NativeRenderer::WrittenSubresources(const Native::ImageEntry* entry, u64 at,
                                         const DrawnRange* range) {
    if (!entry) {
        return;
    }
    ++image_epoch; // FEAT-SGT-089
    auto* written = const_cast<Native::ImageEntry*>(entry);
#if !defined(NDEBUG)
    const bool watched = Native::WatchedTexture(entry->info.guest_address,
                                                entry->info.guest_address + 1);
    const bool first_write = watched && written->write_version.load(std::memory_order_relaxed) == 0;
#endif
    const u64 previous = written->write_version.load(std::memory_order_relaxed);
    const u64 version = at != 0 ? at : ++write_clock;
    // FIX-SGT-072: if a volume fill ran out of memory and a draw has since written the
    // image, retrying the older prefix would overwrite the new draw.
    if (written->rewrite == Native::ImageEntry::Rewrite::Clear &&
        written->info.props.is_volume && written->rewrite_bytes < written->info.guest_size &&
        written->rewrite_clock < version) {
        written->rewrite = Native::ImageEntry::Rewrite::None;
        // FIX-SGT-072 (review): a remembered fill put back for that retry ends with it. Nothing
        // was recorded for it, so no GPU work is left to wait for.
        if (auto claim = registry->ClaimRememberedFill(*written); claim.receipt) {
            claim.receipt->Complete();
        }
    }
    written->write_version.store(version, std::memory_order_relaxed);
    written->written_tick.store(r.scheduler.CurrentTick(), std::memory_order_relaxed); // PERF-SGT-499
    // FIX-198: the frames it was drawn in.
    if (const u64 last = written->written_frame.load(std::memory_order_relaxed); last != frame) {
        written->written_frame_before.store(last, std::memory_order_relaxed);
        written->written_frame.store(frame, std::memory_order_relaxed);
    }
#if !defined(NDEBUG)
    if (watched) {
        // FIX-159 (diagnosis, SHADGT_FRAME_DUMP_ON_STORE=<seconds>): from that long after start,
        // the first write of a watched picture starts a frame dump there (the frames a
        // time-triggered dump never lands on).
        static const double on_store = [] {
            const char* env = Common::DiagEnv("SHADGT_FRAME_DUMP_ON_STORE");
            return env && *env ? std::atof(env) : -1.0;
        }();
        static const auto started = std::chrono::steady_clock::now();
        static bool dumped = false;
        if (on_store >= 0 && !dumped &&
            std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count() >=
                on_store) {
            dumped = true;
            Native::g_dump_request = true;
        }
        if (first_write || Native::WatchSample()) {
            LOG_WARNING(Render_Vulkan, "FIX-157 watch: {} {:#x} {}x{} layers {} written, version {} "
                        "(frame {})", entry->from_cpu ? "texture" : "target",
                        entry->info.guest_address, entry->info.size.width,
                        entry->info.size.height, entry->info.resources.layers,
                        written->write_version.load(), frame);
        }
    }
#endif
    // NAT-111: the textures made of it copy its picture in before their next read.
    boost::container::small_vector<Native::ImageEntry*, 4> dependents;
    {
        std::scoped_lock lock{written->sources_mutex};
        // FIX-208: which subresources hold this picture now. GT7 draws each reflection probe's
        // mips into 18-layer targets six layers (one probe's faces) at a time, and its compute
        // passes write other probes' layers of the cube array those targets are mips of: copied
        // in whole, a target's never-drawn layers (zeros) went over the compute output, and the
        // cockpit and the crowd lit by those probes were black two frames in three.
        const u32 mips = std::max<u32>(written->info.resources.levels, 1);
        const u32 layers = std::max<u32>(written->info.resources.layers, 1);
        auto& subs = written->sub_versions;
        const bool eligible = SubVersionsOn() && mips <= 16 && layers <= 64 &&
                              written->info.type != AmdGpu::ImageType::Color3D;
        const bool partial = range && range->mips != 0 &&
                             (range->mip != 0 || range->mips < mips || range->layer != 0 ||
                              range->layers < layers);
        if (eligible && partial) {
            if (subs.empty()) {
                subs.assign(size_t(mips) * layers, previous);
            }
            for (u32 m = range->mip; m < std::min<u32>(u32(range->mip) + range->mips, mips); ++m) {
                const u32 last = std::min<u32>(u32(range->layer) + std::max<u32>(range->layers, 1),
                                               layers);
                for (u32 l = range->layer; l < last; ++l) {
                    subs[size_t(m) * layers + l] = version;
                }
            }
        } else if (!subs.empty()) {
            std::fill(subs.begin(), subs.end(), version);
        }
        if (WholeSourcesOn()) { // PERF-SGT-212: `dependents` is read only then
            for (auto* texture : written->dependents) {
                texture->sources_dirty.store(true, std::memory_order_relaxed);
                dependents.push_back(texture);
            }
        } else {
            for (auto* texture : written->dependents) {
                texture->sources_dirty.store(true, std::memory_order_relaxed);
            }
        }
    }
    // FIX-207: and the textures made of those (see RefreshSources).
    if (WholeSourcesOn()) {
        for (auto* whole : dependents) {
            std::scoped_lock lock{whole->sources_mutex};
            for (auto* texture : whole->dependents) {
                texture->sources_dirty.store(true, std::memory_order_relaxed);
            }
        }
    }
}

bool NativeRenderer::WholeSourcesOn() {
    // Off unless SHADGT_NATIVE_WHOLE_SOURCES=1: it did not change the black-cockpit rate it was
    // written for (64% of frames with and without), and a whole's version counted as its parts'
    // could pick its older mip 0 over a fresher plain target of the same memory.
    static constinit Common::ReadOnce<bool> on_once;
    const bool on = on_once([] {
        const char* env = std::getenv("SHADGT_NATIVE_WHOLE_SOURCES");
        return env && env[0] == '1';
    });
    return on;
}

void NativeRenderer::LeaveCube(Native::ImageEntry& part) {
    // PERF-GT7-867: a store goes into the small picture again, all of it: nothing of the cube is copied in before.
    part.in_place = false;
    boost::container::small_vector<Native::ImageEntry*, 2> cubes;
    {
        std::scoped_lock lock{part.sources_mutex};
        std::erase_if(part.sources, [&](const Native::SourceLink& link) {
            if (!link.source->in_place) return false;
            cubes.push_back(link.source);
            return true;
        });
    }
    for (auto* cube : cubes) {
        std::scoped_lock lock{cube->sources_mutex};
        std::erase(cube->dependents, &part);
    }
}

std::optional<NativeRenderer::CubePart> NativeRenderer::CubePartOf(Native::ImageEntry& part, const AmdGpu::Image& tsharp,
                                                                   const Shader::ImageResource& desc, u32 num_bindings,
                                                                   DrawBindings& b) {
    const bool storage = desc.is_written;
    const auto& info = part.info;
    const auto no = [&]([[maybe_unused]] const char* why) -> std::optional<CubePart> {
        if (storage && part.in_place && info.resources == VideoCore::SubresourceExtent{}) LeaveCube(part); // (not a cube itself)
#ifdef RYGT_VR_DEV
        if (why) CubeInPlace::Fell(why);
#endif
        return std::nullopt;
    };
#ifdef RYGT_VR_DEV
    CubeInPlace::Tell(frame);
#endif
    if (!RytyVr::Ab::Side('q')) return no(nullptr);
    if (!SubVersionsOn() || !PartSyncOn() || WholeSourcesOn() || in_async) return no("switches or the compute queue");
    if (num_bindings != 1 || desc.is_depth || desc.mip_fallback_mode != Shader::MipStorageFallbackMode::None ||
        desc.post_op == Shader::SharpFetchPostOp::NativeCubeSampling || b.cube_parts.size() == b.cube_parts.capacity()) {
        return no("bound in another way");
    }
    // Of this format nothing goes back to guest memory (QueueWriteback), so nothing is missed there.
    const VideoCore::ImageViewInfo asked{tsharp, desc};
    if (info.pixel_format != vk::Format::eB10G11R11UfloatPack32 || asked.format != info.pixel_format ||
        info.guest_address >= 0xe000000000ULL) {
        return no("another format or memory");
    }
    if (info.resources != VideoCore::SubresourceExtent{} || info.type != AmdGpu::ImageType::Color2D ||
        info.num_samples != 1 || info.size.depth != 1 || !(asked.range == VideoCore::SubresourceRange{}) || asked.min_lod != 0 ||
        tsharp.Address() != info.guest_address || u32(tsharp.width) + 1 != info.size.width ||
        u32(tsharp.height) + 1 != info.size.height || u32(tsharp.Pitch()) != info.pitch) {
        return no("not one level and layer");
    }
    if (!part.image || part.reused.load(std::memory_order_relaxed) || part.needs_upload.load(std::memory_order_acquire)) {
        return no("the small picture is new or stale");
    }
    Native::ImageEntry* entry = nullptr;
    u32 mip = 0, layer = 0;
    if (storage) {
        if (part.from_cpu) return no("not a target");
        // The store's ForgetFillHistory gives up targets whose first clear is on its way to the card.
        if (part.remembered_fill_receipt && !part.remembered_fill_pending &&
            part.remembered_fill_receipt->live.load(std::memory_order_acquire)) {
            return no("the small picture's first clear");
        }
        u32 cubes = 0;
        {
            std::scoped_lock lock{part.sources_mutex};
            for (auto* whole : part.dependents) {
                if (whole->reused.load(std::memory_order_relaxed)) continue; // nothing finds it any more
                entry = whole;
                ++cubes;
            }
        }
        if (cubes != 1) return no(cubes ? "in several pictures" : "in no cube yet");
        Native::SourcePlace place{};
        {
            std::scoped_lock lock{entry->sources_mutex};
            for (const auto& link : entry->sources) {
                if (link.source == &part) place = link.place;
            }
        }
        if (place.mip < 0 || place.layer < 0 || place.src_mip != 0 || place.src_layer != 0 || place.blocks) {
            return no("no place in the cube");
        }
        mip = u32(place.mip), layer = u32(place.layer);
        // As WrittenSubresources asks: else a store would count for all of the cube.
        if (entry->info.resources.levels < 2 || entry->info.resources.levels > 16 || entry->info.resources.layers > 64 ||
            !(vk::ImageUsageFlags{entry->backend_usage} & vk::ImageUsageFlagBits::eStorage)) {
            return no("a cube of another kind");
        }
    } else {
        // The newest picture drawn or stored there, as CheckAndRefreshSources would copy it in.
        boost::container::small_vector<Native::SourceLink, 8> links;
        {
            std::scoped_lock lock{part.sources_mutex};
            links.assign(part.sources.begin(), part.sources.end());
        }
        u64 newest = 0;
        Native::SourcePlace place{};
        for (const auto& link : links) {
            auto& source = *link.source;
            if (&source == &part || !source.image || source.reused.load(std::memory_order_relaxed) ||
                source.write_version.load(std::memory_order_relaxed) == 0) {
                continue;
            }
            const u64 version = SubVersion(source, u32(link.place.src_mip), u32(link.place.src_layer));
            if (version > newest) newest = version, entry = &source, place = link.place;
        }
        u64 own = std::max(part.write_version.load(std::memory_order_relaxed),
                           part.from_cpu ? part.foreign_clock.load(std::memory_order_relaxed) : u64{0});
        if (part.rewrite != Native::ImageEntry::Rewrite::None) own = std::max(own, part.rewrite_clock);
        u64 copied = 0;
        if (const auto held = held_versions.find(&part); held != held_versions.end()) {
            if (const auto at = held->second.find(0); at != held->second.end()) copied = at->second;
        }
        if (!entry || newest <= own || newest < copied) return no("the small picture is the newest");
        if (place.mip != 0 || place.layer != 0 || place.src_mip < 0 || place.src_layer < 0 || place.blocks) {
            return no("no place in the source");
        }
        mip = u32(place.src_mip), layer = u32(place.src_layer);
    }
    const auto& whole = entry->info;
    if (!entry->image || whole.pixel_format != info.pixel_format || !whole.PackedOrdersCompatible(info) ||
        whole.num_samples != 1 || whole.type != AmdGpu::ImageType::Color2D || whole.size.depth != 1) {
        return no("a cube of another kind");
    }
    const auto& made = entry->image->Desc();
    if (made.dim != Native::Rhi::ImageDim::D2 || made.width != whole.size.width || made.height != whole.size.height ||
        mip >= std::max<u32>(made.mips, 1) || mip >= whole.resources.levels || layer >= std::max<u32>(made.layers, 1) ||
        layer >= whole.resources.layers || whole.mips_layout[mip].pitch != info.pitch ||
        std::max(whole.size.width >> mip, 1u) != info.size.width || std::max(whole.size.height >> mip, 1u) != info.size.height) {
        return no("another size or pitch");
    }
    const auto stale = [&] { return entry->from_cpu && entry->needs_upload.load(std::memory_order_acquire); };
    if (stale()) return no("the cube is stale");
    VideoCore::ImageViewInfo view_info = asked;
    view_info.range.base = {.level = u16(mip), .layer = u16(layer)};
    const vk::ImageView view = View(*entry, view_info, storage ? ViewUse::Storage : ViewUse::Sampled);
    if (!view) return no("no view");
    ApplyRewrite(*entry); // a fill of the cube comes first
    if (stale()) return no("the cube is stale");
    if (storage) {
        // Whatever reads the small picture later gets this level first, by its version (CheckAndRefreshSources). Linked
        // before the store is noted, which marks it.
        bool linked;
        {
            std::scoped_lock lock{part.sources_mutex};
            linked = std::ranges::any_of(part.sources, [&](const Native::SourceLink& link) { return link.source == entry; });
            if (!linked) {
                part.sources.push_back({entry, {0, 0, info.size.width, info.size.height, s32(mip), s32(layer)}});
            }
        }
        if (!linked) {
            std::scoped_lock lock{entry->sources_mutex};
            entry->dependents.push_back(&part);
        }
#ifdef RYGT_VR_DEV
        static std::unordered_map<const Native::ImageEntry*, u32> uploads;
        const u32 now = entry->total_uploads.load(std::memory_order_relaxed);
        if (const auto [at, fresh] = uploads.try_emplace(entry, now); at->second != now) {
            CubeInPlace::g_counts.uploads += entry->in_place;
            at->second = now;
        }
#endif
        part.in_place = entry->in_place = true;
        // A fill that waits for the small picture's next use is overwritten by this store.
        part.rewrite = Native::ImageEntry::Rewrite::None;
        if (auto claim = registry->ClaimRememberedFill(part); claim.receipt) claim.receipt->Complete();
    }
    entry->last_use.store(frame, std::memory_order_relaxed);
    const CubePart cube{entry, {u16(mip), 1, u16(layer), 1}, view, storage ? s32(b.stored.size()) : -1};
    b.cube_parts.push_back(cube);
#ifdef RYGT_VR_DEV
    ++(storage ? CubeInPlace::g_counts.stored : CubeInPlace::g_counts.read);
#endif
    return cube;
}

void NativeRenderer::DrawLevelInPlace(Targets& targets, const DrawBindings& b, u64 program) {
    auto* const part = const_cast<Native::ImageEntry*>(targets.colors[0]);
    const auto& info = part->info;
    // (FEAT-SGT-511: a smooth pass draws into its own picture. As one number with the levels, so the function keeps its profile.)
    if (part->from_cpu || info.resources.levels + (u32(targets.state.smooth) << 8) != 1) return;
    // The pictures made of this target, and among them the one it is a level of.
    boost::container::small_vector<std::pair<Native::ImageEntry*, Native::SourcePlace>, 8> made;
    {
        std::scoped_lock lock{part->sources_mutex};
        for (auto* entry : part->dependents) {
            if (entry->reused.load(std::memory_order_relaxed)) continue; // nothing finds it any more
            if (std::ranges::none_of(made, [&](const auto& other) { return other.first == entry; })) made.emplace_back(entry, Native::SourcePlace{});
        }
    }
    Native::ImageEntry* whole = nullptr;
    Native::SourcePlace place{};
    bool several = false;
    for (auto& [entry, at] : made) {
        {
            std::scoped_lock lock{entry->sources_mutex};
            for (const auto& link : entry->sources) {
                if (link.source == part) at = link.place;
            }
        }
        if (at.mip < 0 || entry->info.resources.levels < 2 || entry->info.pixel_format != info.pixel_format) continue;
        // A target goes before a texture (jobs store into it), then the one with more levels.
        const auto rank = [](const Native::ImageEntry& e) { return (e.from_cpu ? 0u : 1000u) + e.info.resources.levels; };
        if (!whole || rank(*entry) > rank(*whole)) {
            whole = entry, place = at, several = false;
        } else {
            several |= rank(*entry) == rank(*whole);
        }
    }
    if (!whole) return;
    const auto no = [&]([[maybe_unused]] const char* why) {
#ifdef RYGT_VR_DEV
        auto& row = LevelInPlace::RowOf(whole->info.guest_address, whole->info.size.width, whole->info.size.height);
        ++row.old, row.program = program;
        if (why) LevelInPlace::Fell(why);
#endif
    };
#ifdef RYGT_VR_DEV
    LevelInPlace::Tell(frame);
#endif
    if (part->level_frame != frame) {
        part->level_frames = part->level_frame != 0 && frame - part->level_frame <= 8 ? part->level_frames + 1 : 1;
        part->level_frame = frame;
    }
    if (!RytyVr::Ab::Side('m')) return no(nullptr);
    if (!SubVersionsOn() || !PartSyncOn() || WholeSourcesOn()) return no("switches");
    if (part->level_frames < 3) return no("not drawn again and again");
    if (targets.depth) return no("with a depth picture");
    if (several) return no("a level of several pictures");
    // Of this format nothing goes back to guest memory (QueueWriteback), so nothing is missed there.
    if (info.pixel_format != vk::Format::eB10G11R11UfloatPack32 || targets.color_formats[0] != info.pixel_format ||
        info.guest_address >= 0xe000000000ULL || (info.guest_size > 256_KB && info.guest_size <= 512_KB && !RytyVr::Ab::Side('w'))) {
        return no("another format or memory");
    }
    const DrawnRange own = targets.color_ranges[0];
    const u32 part_layers = std::max<u32>(info.resources.layers, 1);
    if (!part->image || part->levels_apart || info.num_samples != 1 || info.type != AmdGpu::ImageType::Color2D || info.size.depth != 1 ||
        own.mip != 0 || own.mips != 1 || own.layers == 0 || u32(own.layer) + own.layers > part_layers) {
        return no("the target is of another kind");
    }
    // ForgetFillHistory, below, gives up targets whose first clear is on its way to the card.
    if (part->remembered_fill_receipt && part->remembered_fill_receipt->live.load(std::memory_order_acquire)) {
        return no("the target's first clear");
    }
    if (place.layer < 0 || place.src_mip != 0 || place.src_layer != 0 || place.blocks) return no("no place in the texture");
    const auto& large = whole->info;
    const u32 mip = u32(place.mip), layer = u32(place.layer), layers = std::max<u32>(large.resources.layers, 1);
    if (!whole->image || !large.PackedOrdersCompatible(info) || large.num_samples != 1 || large.type != info.type || large.size.depth != 1 ||
        large.resources.levels > 16 || layers > 64 ||
        !(vk::ImageUsageFlags{whole->backend_usage} & vk::ImageUsageFlagBits::eColorAttachment)) {
        return no("a texture of another kind");
    }
    const auto& texels = whole->image->Desc();
    const auto& target_texels = part->image->Desc();
    if (texels.dim != Native::Rhi::ImageDim::D2 || texels.width != large.size.width || texels.height != large.size.height ||
        target_texels.width != info.size.width || target_texels.height != info.size.height || mip >= std::max<u32>(texels.mips, 1) ||
        mip >= large.resources.levels || layer + part_layers > std::max<u32>(texels.layers, 1) || layer + part_layers > layers ||
        large.mips_layout[mip].pitch != info.pitch || std::max(large.size.width >> mip, 1u) != info.size.width ||
        std::max(large.size.height >> mip, 1u) != info.size.height ||
        (part_layers > 1 && large.mips_layout[mip].size / layers != info.mips_layout[0].size / part_layers)) {
        return no("another size or pitch");
    }
    if (std::ranges::any_of(made, [&](const auto& other) { return other.first != whole && !other.first->from_cpu; })) {
        return no("in another target too");
    }
    bool linked = false, others = false;
    {
        std::scoped_lock lock{part->sources_mutex};
        for (const auto& link : part->sources) {
            linked |= link.source == whole;
            others |= link.source != whole && !link.source->reused.load(std::memory_order_relaxed);
        }
    }
    if (others) return no("the target is made of other pictures");
    // The two programs that make a level of the one above it read just that level; any other may read this one.
    if (std::ranges::find(b.sampled, part) != b.sampled.end() ||
        (std::ranges::find(b.sampled, whole) != b.sampled.end() && program != 0x34c21991339649b3 && program != 0x52201d8f)) {
        return no("read by the same draw");
    }
    const auto stale = [&] { return whole->made_frame == frame || (whole->from_cpu && whole->needs_upload.load(std::memory_order_acquire)); };
    if (stale()) return no("the texture is new or stale");
    // The same view, of the level.
    VideoCore::ImageViewInfo view_info{};
    bool found = false;
    {
        std::scoped_lock lock{views_mutex};
        if (const auto records = views.find(part); records != views.end()) {
            for (const auto& record : records->second) {
                if (record.use != ViewUse::Attachment || *record.view != targets.state.color_attachments[0].image_view) continue;
                view_info = record.info, found = true;
            }
        }
    }
    if (!found || view_info.format != info.pixel_format || view_info.range.base.level != 0 || view_info.range.base.layer != own.layer ||
        view_info.range.extent.layers != own.layers || view_info.min_lod != 0) {
        return no("attached in another way");
    }
    view_info.range.base = {.level = u16(mip), .layer = u16(layer + own.layer)};
    view_info.range.extent.levels = 1;
    const vk::ImageView view = View(*whole, view_info, ViewUse::Attachment);
    if (!view) return no("no view");
    // Whatever reads the target, or is made of it, later gets this level first, by its version (CheckAndRefreshSources).
    // Linked before the draw is noted, which marks them.
    part->drawn_in_place = whole->drawn_in_place = true;
    if (!linked) {
        {
            std::scoped_lock lock{part->sources_mutex};
            part->sources.push_back({whole, {0, 0, info.size.width, info.size.height, place.mip, place.layer}});
        }
        part->sources_dirty.store(true, std::memory_order_relaxed);
        std::scoped_lock lock{whole->sources_mutex};
        if (std::ranges::find(whole->dependents, part) == whole->dependents.end()) whole->dependents.push_back(part);
    }
    for (const auto& [entry, at] : made) {
        if (entry != whole && at.mip >= 0) Native::ImageRegistry::LinkThrough(*entry, *part, at);
    }
    if (part->levels_apart) return no("a picture over it is laid out otherwise");
    // The draw goes over what the level holds: what was cleared, or drawn into the target, since goes in first.
    Stream& s = Ctx().stream;
    const auto commands = s.commands;
    const auto recorded = s.resource_recording_serial;
    ApplyRewrite(*whole);
    if (stale()) return no("the texture is new or stale");
    RefreshSources(*whole);
    const auto& run = s.level_run;
    const auto in_run = [&] { return run.epoch == s.written.epoch && std::ranges::find(run.entries, whole) != run.entries.end(); };
    // (An attachment written by something else than such draws; two draws into other levels don't wait for each other.)
    if (s.commands != commands || s.resource_recording_serial != recorded || (s.written.Contains(whole, false) && !in_run())) {
        GlobalBarrier();
    }
    whole->last_use.store(frame, std::memory_order_relaxed);
#ifdef RYGT_VR_DEV
    auto& row = LevelInPlace::RowOf(large.guest_address, large.size.width, large.size.height);
    ++row.drawn, row.program = program;
    static u64 draws = 0;
    if (LevelInPlace::Checked() && draws++ % 37 == 0) {
        // The target gets what the level holds; the draw is made in both, and CheckLevel compares.
        GlobalBarrier();
        s.cmd.copyImage(vk::Image{Handle<VkImage_T>(whole->image->NativeHandle())}, vk::ImageLayout::eGeneral,
                        vk::Image{Handle<VkImage_T>(part->image->NativeHandle())}, vk::ImageLayout::eGeneral,
                        vk::ImageCopy{
                            .srcSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor, .mipLevel = mip,
                                            .baseArrayLayer = layer + own.layer, .layerCount = own.layers},
                            .dstSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor, .mipLevel = 0, .baseArrayLayer = own.layer,
                                            .layerCount = own.layers},
                            .extent = {info.size.width, info.size.height, 1},
                        });
        ++s.commands;
        GlobalBarrier();
        targets.level_view = targets.state.color_attachments[0].image_view;
        targets.level_range = own;
    }
#endif
    targets.level = part;
    targets.colors[0] = whole;
    targets.color_ranges[0] = {.mip = u16(mip), .mips = 1, .layer = u16(layer + own.layer), .layers = own.layers};
    targets.state.color_attachments[0].image_view = view;
    Ctx().pass_kept = false; // the pass that is kept is the target's
}

bool NativeRenderer::DrawCornerInPlace(Targets& targets, const DrawBindings& b, const AmdGpu::Regs& regs, const Shader::Info* fs) {
    auto* const part = const_cast<Native::ImageEntry*>(targets.colors[0]);
    const auto& info = part->info;
    const u32 width = targets.state.width, height = targets.state.height;
    // Only the glow's pictures: of this format nothing goes back to guest memory (QueueWriteback). Larger targets of the two programs
    // are looked at too, as smaller pictures drawn later may lie in their corner.
    // (FEAT-SGT-511: a smooth pass counts as an address too high, so the function keeps its profile.)
    if (part->from_cpu || info.pixel_format != vk::Format::eB10G11R11UfloatPack32 || targets.color_formats[0] != info.pixel_format ||
        (info.guest_address | u64(targets.state.smooth) << 40) >= 0xe000000000ULL || width == 0 || height == 0) {
        return false;
    }
    const bool all = width == info.size.width && height == info.size.height;
    if (all ? !part->drawn_in_place : (width > CornerInPlace::MaxSide || height > CornerInPlace::MaxSide)) return false;
    const auto no = [&]([[maybe_unused]] const char* why) {
#ifdef RYGT_VR_DEV
        ++CornerInPlace::g_counts.old;
        if (why) CornerInPlace::Fell(why);
#endif
        return false;
    };
#ifdef RYGT_VR_DEV
    CornerInPlace::Tell(frame);
#endif
    if (!RytyVr::Ab::Side('2')) return no(nullptr);
    if (!SubVersionsOn() || !PartSyncOn() || WholeSourcesOn()) return no("switches");
    const DrawnRange own = targets.color_ranges[0];
    if (!part->image || part->levels_apart || info.resources != VideoCore::SubresourceExtent{} || info.num_samples != 1 ||
        info.type != AmdGpu::ImageType::Color2D || info.size.depth != 1 || targets.depth || own.mip != 0 || own.mips != 1 ||
        own.layer != 0 || own.layers != 1 || targets.state.color_attachments[0].is_clear) {
        return no("a target of another kind");
    }
    // The draw leaves nothing of what was there: a rectangle over the whole viewport, and that over all of the picture.
    if (fs->has_discard || (regs.num_indices != 3 && regs.num_indices != 4) || regs.blend_control[0].enable ||
        (regs.color_target_mask.GetMask(0) & 7u) != 7u) {
        return no("blended, or not a rectangle");
    }
    DynamicState geometry{};
    auto* const previous = Rasterizer::t_dynamic_state;
    Rasterizer::t_dynamic_state = &geometry;
    r.UpdateViewportScissorState();
    Rasterizer::t_dynamic_state = previous;
    if (geometry.viewports.empty() || geometry.scissors.empty()) return no("not over all of it");
    const auto& vp = geometry.viewports[0];
    const auto& sc = geometry.scissors[0];
    const auto spans = [](float from, float length, u32 size) {
        return std::abs(std::min(from, from + length)) < 0.01f && std::abs(std::abs(length) - float(size)) < 0.01f;
    };
    if (!spans(vp.x, vp.width, width) || !spans(vp.y, vp.height, height) || sc.offset.x > 0 || sc.offset.y > 0 ||
        s64(sc.offset.x) + sc.extent.width < width || s64(sc.offset.y) + sc.extent.height < height) {
        return no("not over all of it");
    }
    if (std::ranges::find(b.sampled, part) != b.sampled.end()) return no("read by the same draw");
    if (all) {
        // The smaller pictures drawn in place since would be copied into its corner before, only to be drawn over.
#ifdef RYGT_VR_DEV
        ++CornerInPlace::g_counts.whole;
#endif
        return true;
    }
    // ForgetFillHistory (NoteWrites) gives up targets whose first clear is on its way to the card.
    if (part->remembered_fill_receipt && part->remembered_fill_receipt->live.load(std::memory_order_acquire)) {
        return no("the target's first clear");
    }
    // The texture the next step reads: of just this size at the target's address.
    boost::container::small_vector<std::pair<Native::ImageEntry*, Native::SourcePlace>, 8> made;
    {
        std::scoped_lock lock{part->sources_mutex};
        for (auto* entry : part->dependents) {
            if (entry->reused.load(std::memory_order_relaxed)) continue; // nothing finds it any more
            if (std::ranges::none_of(made, [&](const auto& other) { return other.first == entry; })) made.emplace_back(entry, Native::SourcePlace{});
        }
    }
    Native::ImageEntry* texture = nullptr;
    bool several = false;
    for (auto& [entry, at] : made) {
        {
            std::scoped_lock lock{entry->sources_mutex};
            for (const auto& link : entry->sources) {
                if (link.source == part) at = link.place;
            }
        }
        const auto& small = entry->info;
        if (!entry->from_cpu || small.guest_address != info.guest_address || small.size.width != width || small.size.height != height ||
            small.pixel_format != info.pixel_format || small.resources != info.resources) {
            continue;
        }
        if (at.mip != 0 || at.layer != 0 || at.src_mip != 0 || at.src_layer != 0 || at.blocks || at.width != width || at.height != height) continue;
        several |= texture != nullptr;
        texture = entry;
    }
    if (!texture) return no("no texture of that size yet");
    if (several) return no("several textures of that size");
    if (texture->level_frame != frame) {
        texture->level_frames = texture->level_frame != 0 && frame - texture->level_frame <= 8 ? texture->level_frames + 1 : 1;
        texture->level_frame = frame;
    }
    if (texture->level_frames < 3) return no("not drawn again and again");
    const auto& small = texture->info;
    if (!texture->image || small.num_samples != 1 || small.type != info.type || small.size.depth != 1 || small.pitch != info.pitch ||
        !small.PackedOrdersCompatible(info) || !(vk::ImageUsageFlags{texture->backend_usage} & vk::ImageUsageFlagBits::eColorAttachment)) {
        return no("a texture of another kind");
    }
    const auto& texels = texture->image->Desc();
    if (texels.dim != Native::Rhi::ImageDim::D2 || texels.width != width || texels.height != height) return no("a texture of another kind");
    if (texture->made_frame == frame || texture->needs_upload.load(std::memory_order_acquire)) return no("the texture is new or stale");
    if (std::ranges::find(b.sampled, texture) != b.sampled.end()) return no("read by the same draw");
    VideoCore::ImageViewInfo view_info{};
    bool found = false;
    {
        std::scoped_lock lock{views_mutex};
        if (const auto records = views.find(part); records != views.end()) {
            for (const auto& record : records->second) {
                if (record.use != ViewUse::Attachment || *record.view != targets.state.color_attachments[0].image_view) continue;
                view_info = record.info, found = true;
            }
        }
    }
    if (!found || view_info.format != info.pixel_format || !(view_info.range == VideoCore::SubresourceRange{}) || view_info.min_lod != 0) {
        return no("attached in another way");
    }
    const vk::ImageView view = View(*texture, view_info, ViewUse::Attachment);
    if (!view) return no("no view");
    // Whatever reads the target, or is made of it, takes this corner in first, by its version. Linked before the draw is noted.
    part->drawn_in_place = texture->drawn_in_place = true;
    bool linked = false;
    {
        std::scoped_lock lock{part->sources_mutex};
        linked = std::ranges::any_of(part->sources, [&](const Native::SourceLink& link) { return link.source == texture; });
        if (!linked) part->sources.push_back({texture, {0, 0, width, height}});
    }
    if (!linked) {
        std::scoped_lock lock{texture->sources_mutex};
        if (std::ranges::find(texture->dependents, part) == texture->dependents.end()) texture->dependents.push_back(part);
    }
    for (const auto& [entry, at] : made) {
        if (entry != texture && at.mip >= 0) Native::ImageRegistry::LinkThrough(*entry, *part, at);
    }
    if (part->levels_apart) return no("a picture over it is laid out otherwise");
    // A fill that waits for the texture's next use is drawn over whole.
    texture->rewrite = Native::ImageEntry::Rewrite::None;
    if (auto claim = registry->ClaimRememberedFill(*texture); claim.receipt) claim.receipt->Complete();
    Stream& s = Ctx().stream;
    const auto& run = s.level_run;
    if (s.written.Contains(texture, false) && (run.epoch != s.written.epoch || std::ranges::find(run.entries, texture) == run.entries.end())) {
        GlobalBarrier(); // an attachment written by something else than such draws
    }
    texture->last_use.store(frame, std::memory_order_relaxed);
#ifdef RYGT_VR_DEV
    ++CornerInPlace::g_counts.drawn;
    static u64 draws = 0;
    if (LevelInPlace::Checked() && draws++ % 37 == 0) { // made in the target too, over what it holds now: a texel left out would differ
        targets.level_view = targets.state.color_attachments[0].image_view;
        targets.level_range = own;
    }
#endif
    targets.level = part;
    targets.colors[0] = texture;
    targets.state.color_attachments[0].image_view = view;
    Ctx().pass_kept = false; // the pass that is kept is the target's
    return true;
}

#ifdef RYGT_VR_DEV
void NativeRenderer::CheckLevel(const Targets& targets, u64 program) {
    struct Check {
        std::unique_ptr<Native::Rhi::Buffer> texels; ///< the texture's level, then the target
        u64 half = 0, tick = 0, frame = 0, program = 0;
        VAddr whole = 0;
        DrawnRange range{};
        u32 width = 0;
    };
    static std::vector<Check> waiting; // the recorder's
    static u64 same = 0, wrong = 0, blank = 0;
    const u64 done = r.scheduler.GetWorkSemaphore()->KnownGpuTick();
    std::erase_if(waiting, [&](const Check& check) {
        if (check.tick > done) return false;
        check.texels->Invalidate(0, check.half * 2);
        const u8* const bytes = check.texels->Mapped();
        u64 differ = 0, first = 0, lit = 0;
        for (u64 at = 0; at < check.half; at += 4) {
            u32 got, wanted;
            std::memcpy(&got, bytes + at, 4);
            std::memcpy(&wanted, bytes + check.half + at, 4);
            lit += wanted != 0;
            if (got != wanted && differ++ == 0) first = at / 4;
        }
        blank += lit == 0;
        ++(differ ? wrong : same);
        if (differ && wrong <= 100) {
            std::fprintf(stderr, "[level] DIFFERS: frame %llu, ps %llx, texture %llx level %u layers %u+%u: %llu of %llu texels, first %llu "
                         "(%u a row)\n", (unsigned long long)check.frame, (unsigned long long)check.program, (unsigned long long)check.whole,
                         u32(check.range.mip), u32(check.range.layer), u32(check.range.layers), (unsigned long long)differ,
                         (unsigned long long)(check.half / 4), (unsigned long long)first, check.width);
        }
        if (static u64 told = 0; same + wrong >= told + 100) {
            told = same + wrong;
            std::fprintf(stderr, "[level] check: %llu draws the same (%llu of all compared were black), %llu differ\n", (unsigned long long)same,
                         (unsigned long long)blank, (unsigned long long)wrong);
        }
        return true;
    });
    if (waiting.size() >= 16) return;
    const auto& whole = targets.colors[0]->info;
    const u32 width = std::max(whole.size.width >> targets.color_ranges[0].mip, 1u); // (of PERF-GT7-870's target only the corner)
    const u32 height = std::max(whole.size.height >> targets.color_ranges[0].mip, 1u);
    const u64 half = u64(width) * height * 4 * targets.level_range.layers;
    Check check{.half = half, .frame = frame, .program = program, .whole = whole.guest_address,
                .range = targets.color_ranges[0], .width = width};
    check.texels = device->CreateBuffer({.size = half * 2,
                                         .usage = Native::Rhi::BufferUsageTransferDst | Native::Rhi::BufferUsageStorage,
                                         .memory = Native::Rhi::MemoryKind::Readback,
                                         .name = "level check"});
    if (!check.texels || !check.texels->Mapped()) return;
    const vk::Buffer buffer{Handle<VkBuffer_T>(check.texels->NativeHandle())};
    const auto region = [&](const DrawnRange& range, u64 offset) {
        return vk::BufferImageCopy{
            .bufferOffset = offset,
            .imageSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor, .mipLevel = range.mip, .baseArrayLayer = range.layer,
                              .layerCount = range.layers},
            .imageOffset = {0, 0, 0},
            .imageExtent = {width, height, 1},
        };
    };
    Stream& s = Ctx().stream;
    GlobalBarrier();
    s.cmd.copyImageToBuffer(vk::Image{Handle<VkImage_T>(targets.colors[0]->image->NativeHandle())}, vk::ImageLayout::eGeneral, buffer,
                            region(targets.color_ranges[0], 0));
    s.cmd.copyImageToBuffer(vk::Image{Handle<VkImage_T>(targets.level->image->NativeHandle())}, vk::ImageLayout::eGeneral, buffer,
                            region(targets.level_range, half));
    ++s.commands;
    GlobalBarrier();
    check.tick = r.scheduler.CurrentTick() + 1;
    waiting.push_back(std::move(check));
}
#endif

u64 NativeRenderer::WholeVersion(Native::ImageEntry& source) {
    // FIX-207: a target made of targets (its mips drawn as targets of their own) holds a picture
    // as new as the newest of them.
    u64 version = source.write_version.load(std::memory_order_relaxed);
    if (!WholeSourcesOn()) {
        return version;
    }
    std::scoped_lock lock{source.sources_mutex};
    for (const auto& link : source.sources) {
        if (link.source->image && !link.source->reused.load(std::memory_order_relaxed)) {
            version = std::max(version, link.source->write_version.load(std::memory_order_relaxed));
        }
    }
    return version;
}

void NativeRenderer::RefreshSources(Native::ImageEntry& texture) {
    if (read_clean_sources && !texture.sources_dirty.load(std::memory_order_relaxed) &&
        !Native::OrderedTiming::Enabled() &&
        !(Common::DiagnosticsBuilt && Rasterizer::Traced(texture.info.guest_address, texture.info.guest_size))) {
        return;
    }
    CheckAndRefreshSources(texture);
}

void NativeRenderer::CheckAndRefreshSources(Native::ImageEntry& texture) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::RefreshSources}; // DIAG-SGT-023
    // NAT-111: only when one of its targets was drawn since the last time.
    const bool traced = Rasterizer::Traced(texture.info.guest_address, texture.info.guest_size);
    if (!texture.sources_dirty.exchange(false, std::memory_order_relaxed)) {
        if (traced) {
            LOG_WARNING(Render_Vulkan, "DIAG-165: texture {:#x} {}x{} not dirty (frame {})",
                        texture.info.guest_address, texture.info.size.width,
                        texture.info.size.height, DebugState.GetFrameNum());
        }
        return;
    }
    ++image_epoch; // FEAT-SGT-089: the next draw into one of its sources marks it again
    // FIX-207: textures made of a target that is itself made of targets. GT7 draws each
    // reflection probe into a 128x128 cube target and its mips 1-7 as targets of their own
    // (FIX-197 copies those into the cube target), and the lighting samples the probe through a
    // texture of another layout over the same memory, made of the cube target only: just the
    // target's mip 0 was copied in, the texture's other mips stayed empty, and the cockpit and
    // the crowd lit by them were black in most frames. Such a whole is brought up to date first,
    // and all its mips are copied. SHADGT_NATIVE_WHOLE_SOURCES=0 turns it off.
    static thread_local u32 refresh_depth = 0;
    if (WholeSourcesOn() && refresh_depth == 0) {
        boost::container::small_vector<Native::ImageEntry*, 8> links;
        {
            std::scoped_lock lock{texture.sources_mutex};
            for (const auto& link : texture.sources) {
                if (link.source != &texture) {
                    links.push_back(link.source);
                }
            }
        }
        ++refresh_depth;
        for (auto* source : links) {
            bool whole;
            {
                std::scoped_lock lock{source->sources_mutex};
                whole = !source->sources.empty();
            }
            if (whole) {
                RefreshSources(*source);
            }
        }
        --refresh_depth;
    }
    static thread_local std::vector<Native::SourceLink> sources;
    {
        std::scoped_lock lock{texture.sources_mutex};
        if (texture.sources.empty()) {
            return;
        }
        sources.assign(texture.sources.begin(), texture.sources.end());
    }
    // Per subresource of the texture, the newest picture drawn for it (several layouts take
    // turns in the same memory), when newer than what the texture holds.
    struct Pick {
        Native::ImageEntry* source;
        Native::SourcePlace place;
        u64 version;
        u32 run_layers = 0; ///< FIX-208: layers of a per-layer run (0: as many as fit)
    };
    boost::container::small_vector<Pick, 16> picks;
    auto& held = held_versions[&texture];
    // FIX-200: a texture's memory rewritten by a GPU buffer write counts as its own picture then.
    const u64 foreign =
        texture.from_cpu ? texture.foreign_clock.load(std::memory_order_relaxed) : u64{0};
    const u64 own = std::max(texture.write_version.load(std::memory_order_relaxed), foreign);
    const auto pick_whole = [&](Native::ImageEntry* source, const Native::SourcePlace& place) {
        const u64 version = WholeVersion(*source); // FIX-207
        const u32 key = (u32(place.mip) << 16) | u32(place.layer);
        if (version <= std::max(held[key], own)) {
            return;
        }
        const auto same = std::ranges::find_if(picks, [&](const Pick& pick) {
            return pick.run_layers == 0 && pick.place.mip == place.mip &&
                   pick.place.layer == place.layer;
        });
        if (same == picks.end()) {
            picks.push_back({source, place, version});
        } else if (version > same->version) {
            *same = {source, place, version};
        }
    };
    if (!SubVersionsOn()) {
        for (const auto& [source, place] : sources) {
            if (WholeVersion(*source) == 0 || !source->image ||
                source->reused.load(std::memory_order_relaxed)) {
                continue; // FIX-157: a reused one is stale
            }
            pick_whole(source, place);
        }
    } else {
        // FIX-208: per layer of the texture, the newest picture any source drew there, against
        // what the texture holds in that layer; then runs of layers one source drew at once.
        struct LayerPick {
            u32 key;
            Native::ImageEntry* source;
            Native::SourcePlace place;
            u32 offset;
            u64 version;
        };
        boost::container::small_vector<LayerPick, 64> best;
        // PERF-GT7-135: kept by the thread, as `sources` above (the nested refreshes of FIX-207 are
        // over by now): each source's copy had a list allocated and freed at every refresh.
        static thread_local std::vector<u64> source_subs;
        for (const auto& [source, place] : sources) {
            if (WholeVersion(*source) == 0 || !source->image ||
                source->reused.load(std::memory_order_relaxed)) {
                continue; // FIX-157: a reused one is stale
            }
            const u32 src_layers = std::max<u32>(source->image->Desc().layers, 1u);
            const u32 dst_layers = std::max<u32>(texture.image->Desc().layers, 1u);
            const u32 count = std::max<u32>(
                1u, std::min<u32>(src_layers - std::min<u32>(u32(place.src_layer), src_layers),
                                  dst_layers - std::min<u32>(u32(place.layer), dst_layers)));
            if (count > 64 || src_layers > 64 || dst_layers > 64) {
                pick_whole(source, place); // big arrays: one version for all, as before
                continue;
            }
            {
                std::scoped_lock lock{source->sources_mutex};
                source_subs = source->sub_versions;
            }
            const u64 source_version = source->write_version.load(std::memory_order_relaxed);
            for (u32 offset = 0; offset < count; ++offset) {
                const u32 src_layer = u32(place.src_layer) + offset;
                const size_t at = size_t(place.src_mip) * src_layers + src_layer;
                const u64 version = at < source_subs.size() ? source_subs[at] : source_version;
                if (version == 0) {
                    continue; // never drawn there
                }
                const u32 layer = u32(place.layer) + offset;
                const u32 key = (u32(place.mip) << 16) | layer;
                const u64 holds =
                    std::max({held[key], SubVersion(texture, u32(place.mip), layer), foreign});
                if (version <= holds) {
                    continue;
                }
                const auto same = std::ranges::find_if(
                    best, [&](const LayerPick& pick) { return pick.key == key; });
                if (same == best.end()) {
                    best.push_back({key, source, place, offset, version});
                } else if (version > same->version) {
                    *same = {key, source, place, offset, version};
                }
            }
        }
        std::ranges::sort(best, [](const LayerPick& a, const LayerPick& b) {
            return std::tie(a.source, a.place.mip, a.place.src_mip, a.place.layer, a.offset) <
                   std::tie(b.source, b.place.mip, b.place.src_mip, b.place.layer, b.offset);
        });
        for (size_t i = 0; i < best.size();) {
            size_t j = i + 1;
            while (j < best.size() && best[j].source == best[i].source &&
                   best[j].place.mip == best[i].place.mip &&
                   best[j].place.src_mip == best[i].place.src_mip &&
                   best[j].place.layer == best[i].place.layer &&
                   best[j].place.src_layer == best[i].place.src_layer &&
                   best[j].offset == best[j - 1].offset + 1 &&
                   best[j].version == best[i].version) {
                ++j;
            }
            Native::SourcePlace place = best[i].place;
            place.layer += s32(best[i].offset);
            place.src_layer += s32(best[i].offset);
            picks.push_back({best[i].source, place, best[i].version, u32(j - i)});
            i = j;
        }
    }
    if (traced) {
        // DIAG-165: each source's version against what the texture holds.
        std::string text;
        for (const auto& [source, place] : sources) {
            text += fmt::format(" {}x{}p{}:{}@{}{}", source->info.size.width,
                                source->info.size.height, source->info.pitch,
                                vk::to_string(source->info.pixel_format),
                                source->write_version.load(std::memory_order_relaxed),
                                source->reused.load(std::memory_order_relaxed) ? "(reused)" : "");
        }
        LOG_WARNING(Render_Vulkan, "DIAG-165: texture {:#x} {}x{}p{}:{} own {} held {} picks {}:{} "
                    "(frame {})", texture.info.guest_address, texture.info.size.width,
                    texture.info.size.height, texture.info.pitch,
                    vk::to_string(texture.info.pixel_format), own, held[0], picks.size(), text,
                    DebugState.GetFrameNum());
    }
    if (picks.empty()) {
        return;
    }
#ifdef RYGT_VR_DEV
    if (texture.in_place) { // PERF-GT7-867
        for (const auto& pick : picks) {
            auto& c = CubeInPlace::g_counts;
            ++(texture.info.resources.levels <= 1 ? c.back : pick.place.mip == 0 ? c.tops : c.levels);
        }
    }
    if (CornerInPlace::On()) { // PERF-GT7-870
        for (const auto& pick : picks) {
            const auto& from = *pick.source;
            const bool out = from.drawn_in_place && from.from_cpu && from.info.resources.levels <= 1;
            CornerInPlace::g_counts.back += out;
            CornerInPlace::g_counts.less += out && from.info.size.width < std::max(texture.info.size.width >> pick.place.mip, 1u);
            CornerInPlace::g_counts.copies += texture.drawn_in_place && texture.from_cpu && texture.info.resources.levels <= 1;
        }
    }
    if (texture.drawn_in_place) { // PERF-GT7-869
        for (const auto& pick : picks) {
            if (texture.info.resources.levels <= 1 && pick.source->info.resources.levels <= 1) continue; // (870's)
            const auto& whole = texture.info.resources.levels > 1 ? texture.info : pick.source->info;
            auto& row = LevelInPlace::RowOf(whole.guest_address, whole.size.width, whole.size.height);
            ++(texture.info.resources.levels > 1 ? row.into : row.back);
        }
    }
#endif
    Stream& s = Begin();
    for (const auto& pick : picks) {
        ApplyRewrite(*pick.source); // NAT-122
    }
    const Native::ImageEntry* const self = &texture;
    // The texture's own upload goes first (PERF-109: it too).
    PrepareImages(std::span<const Native::ImageEntry* const>{&self, 1});
    boost::container::small_vector<const Native::ImageEntry*, 16> from;
    for (const auto& pick : picks) from.push_back(pick.source);
    BarrierForFill(s, &texture, from); // the sources' pictures are written
    const vk::Image dst{Handle<VkImage_T>(texture.image->NativeHandle())};
    for (const auto& pick : picks) {
        const auto& place = pick.place;
        // FIX-GT7-127: into a block-compressed texture from a target of one texel per block, the
        // extent counts the source's texels (Vulkan's rule between compressed and uncompressed
        // formats): the level's blocks.
        const u32 block_dim = place.blocks ? 4u : 1u;
        const u32 width = std::min(
            {place.width,
             (std::max(texture.info.size.width >> place.mip, 1u) + block_dim - 1) / block_dim,
             std::max(pick.source->info.size.width >> place.src_mip, 1u)});
        const u32 height = std::min(
            {place.height,
             (std::max(texture.info.size.height >> place.mip, 1u) + block_dim - 1) / block_dim,
             std::max(pick.source->info.size.height >> place.src_mip, 1u)});
        // NAT-125: a layered target (a cube's faces drawn in one pass, the layer from the
        // vertex shader) gives all its layers; NAT-131: from the layer the texture starts at.
        const u32 layers =
            pick.run_layers != 0
                ? pick.run_layers // FIX-208: the layers this source drew last
                : std::max<u32>(
                      1u, std::min<u32>(std::max<u32>(pick.source->image->Desc().layers, 1u) -
                                            u32(place.src_layer),
                                        std::max<u32>(texture.image->Desc().layers, 1u) -
                                            u32(place.layer)));
        const vk::ImageCopy region{
            .srcSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor,
                            .mipLevel = u32(place.src_mip),
                            .baseArrayLayer = u32(place.src_layer),
                            .layerCount = layers},
            .srcOffset = {0, 0, 0},
            .dstSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor,
                            .mipLevel = u32(place.mip),
                            .baseArrayLayer = u32(place.layer),
                            .layerCount = layers},
            .dstOffset = {0, 0, 0},
            .extent = {width, height, 1},
        };
        CmdBuf{s.cmd}.copyImage(vk::Image{Handle<VkImage_T>(pick.source->image->NativeHandle())},
                                vk::ImageLayout::eGeneral, dst, vk::ImageLayout::eGeneral, region);
        GpuNote(s, [&](std::string& note) { // DIAG-GT7-749
            note += fmt::format(" copy {:x} {}x{}m{}l{}->{:x} {}x{}m{}l{}x{} {}", pick.source->info.guest_address, width, height, place.src_mip,
                                place.src_layer, texture.info.guest_address, texture.info.size.width, texture.info.size.height, place.mip,
                                place.layer, layers, vk::to_string(texture.info.pixel_format));
        });
        // FIX-207: a whole made of targets gives its other mips too (brought up to date above).
        bool whole = false;
        if (WholeSourcesOn()) {
            std::scoped_lock lock{pick.source->sources_mutex};
            whole = !pick.source->sources.empty();
        }
        const u32 src_mips = std::max<u32>(pick.source->image->Desc().mips, 1u);
        const u32 dst_mips = std::max<u32>(texture.image->Desc().mips, 1u);
        // Not for FIX-GT7-127's blocks: each level has its own target.
        for (u32 m = 1; whole && !place.blocks && u32(place.src_mip) + m < src_mips &&
                        u32(place.mip) + m < dst_mips;
             ++m) {
            vk::ImageCopy mip = region;
            mip.srcSubresource.mipLevel = u32(place.src_mip) + m;
            mip.dstSubresource.mipLevel = u32(place.mip) + m;
            mip.extent.width = std::max(std::min(texture.info.size.width >> (place.mip + m),
                                                 pick.source->info.size.width >> (place.src_mip + m)),
                                        1u);
            mip.extent.height = std::max(std::min(texture.info.size.height >> (place.mip + m),
                                                  pick.source->info.size.height >> (place.src_mip + m)),
                                         1u);
            CmdBuf{s.cmd}.copyImage(
                vk::Image{Handle<VkImage_T>(pick.source->image->NativeHandle())},
                vk::ImageLayout::eGeneral, dst, vk::ImageLayout::eGeneral, mip);
        }
        if (Rasterizer::Traced(texture.info.guest_address, texture.info.guest_size)) {
            LOG_WARNING(Render_Vulkan,
                        "NAT-130: texture {:#x} {}x{} mips {} layers {} <- target {:#x} {}x{} "
                        "layers {} at mip {} layer {} ({} layers, version {})",
                        texture.info.guest_address, texture.info.size.width,
                        texture.info.size.height, texture.info.resources.levels,
                        texture.info.resources.layers, pick.source->info.guest_address,
                        pick.source->info.size.width, pick.source->info.size.height,
                        pick.source->info.resources.layers, place.mip, place.layer, layers,
                        pick.version);
        }
        if (SeqTraced(&texture) || SeqTraced(pick.source)) {
            LOG_WARNING(Render_Vulkan, "DIAG-208: frame {} copy {:#x} mip {} layer {} -> {:#x} "
                        "mip {} layer {} x{} ({}x{}) v{} (own {}, run {})", frame,
                        pick.source->info.guest_address, place.src_mip, place.src_layer,
                        texture.info.guest_address, place.mip, place.layer, layers, width,
                        height, pick.version, own, pick.run_layers); // DIAG-208 (diagnosis)
        }
        if (pick.run_layers != 0) {
            for (u32 i = 0; i < pick.run_layers; ++i) {
                held[(u32(place.mip) << 16) | (u32(place.layer) + i)] = pick.version; // FIX-208
            }
        } else {
            held[(u32(place.mip) << 16) | u32(place.layer)] = pick.version;
        }
        // DIAG-181 (diagnosis): copies into tiny textures.
        static const bool small_links = Common::DiagEnv("SHADGT_DIAG_SMALL_LINKS") != nullptr;
        static u32 small_logged = 0;
        if (small_links && texture.info.size.width <= 8 && texture.info.size.height <= 8 &&
            small_logged++ < 300) {
            LOG_WARNING(Render_Vulkan, "DIAG-181: frame {} texture {:#x} {}x{} {} <- target {:#x} "
                        "{}x{} {} (version {}, own {}) at mip {} layer {}", frame,
                        texture.info.guest_address, texture.info.size.width,
                        texture.info.size.height, vk::to_string(texture.info.pixel_format),
                        pick.source->info.guest_address, pick.source->info.size.width,
                        pick.source->info.size.height,
                        vk::to_string(pick.source->info.pixel_format), pick.version, own,
                        place.mip, place.layer);
        }
    }
    FillRecorded(s);
    s.written.Add(&texture, s.hud); // read after the next barrier
    if (traced) {
        std::string what;
        for (const auto& pick : picks) {
            what += fmt::format(" {:#x} {}x{} {} v{}", pick.source->info.guest_address,
                                pick.source->info.size.width, pick.source->info.size.height,
                                vk::to_string(pick.source->info.pixel_format), pick.version);
        }
        ProbeRefresh(texture, what); // DIAG-179 (diagnosis)
    }
    NATIVE_DIAGNOSTIC(stats.source_copies += picks.size());
    ++s.commands;
}


namespace {
std::atomic<bool> g_shadow_tiles_off{}; ///< PERF-GT7-734: something else wrote the map: whole copies from then on

/// PERF-GT7-734: what the carrying costs, every ten seconds (SHADGT_VR_SHADOW_TILE=1 or 2).
void CountShadowCarry(bool to_depth, bool tile, u64 bytes, u64 frame) {
    static std::array<u64, 4> copies{}, sizes{};
    static u64 pictures = 0, last_frame = ~u64{0}, first_frame = frame;
    static auto from = std::chrono::steady_clock::now();
    const u32 kind = (tile ? 2 : 0) + (to_depth ? 1 : 0);
    ++copies[kind], sizes[kind] += bytes;
    if (frame != last_frame) ++pictures, last_frame = frame;
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - from).count();
    if (seconds < 10.0) return;
    std::fprintf(stderr, "[vr] shadow map carried over in %llu of %llu frames, %.1f s: whole to R16 %llu (%llu MiB), whole to depth %llu (%llu MiB), "
                 "tiles to depth %llu (%llu MiB)\n", (unsigned long long)pictures, (unsigned long long)(frame - first_frame), seconds,
                 (unsigned long long)copies[0], (unsigned long long)(sizes[0] >> 20), (unsigned long long)copies[1],
                 (unsigned long long)(sizes[1] >> 20), (unsigned long long)copies[3], (unsigned long long)(sizes[3] >> 20));
    copies = {}, sizes = {}, pictures = 0, first_frame = frame, from = now;
}
} // namespace

int NativeRenderer::ShadowTileMode() {
    static const int mode = [] {
        const char* env = std::getenv("SHADGT_VR_SHADOW_TILE");
        return env && (env[0] == '1' || env[0] == '2') ? env[0] - '0' : 0;
    }();
    return mode == 1 && (g_shadow_tiles_off.load(std::memory_order_relaxed) || !RytyVr::Ab::Side('s')) ? 2 : mode;
}

NativeRenderer::ShadowTiles* NativeRenderer::PendingTiles(const Native::ImageEntry& color) {
    for (auto& tiles : shadow_tiles) {
        if (tiles.count != 0 && tiles.color == &color) return &tiles;
    }
    return nullptr;
}

/// PERF-GT7-734: before the dispatch: whether all but its tile is in the depth picture, so that the tile alone is to
/// be carried over later. If not, the R16 picture is whole and is copied whole, as before.
bool NativeRenderer::ShadowTileReady(const Native::ImageEntry& color) {
    Native::ImageEntry* const depth = DepthTwinOf(color);
    if (!depth) return false;
    {
        auto& target = const_cast<Native::ImageEntry&>(color);
        std::scoped_lock lock{target.sources_mutex};
        if (!target.dependents.empty()) { // a texture is made of this picture and would copy its old parts too
            static bool told = false;
            if (!std::exchange(told, true)) {
                std::fprintf(stderr, "[vr] SHADGT_VR_SHADOW_TILE: a texture is made of the shadow map's R16 picture; it is copied whole\n");
            }
            return false;
        }
    }
    const u64 own = color.write_version.load(std::memory_order_relaxed);
    ShadowTiles* const tiles = PendingTiles(color);
    if (tiles && tiles->depth == depth && tiles->version == own && depth->write_version.load(std::memory_order_relaxed) < own &&
        tiles->uploads == color.total_uploads.load(std::memory_order_relaxed)) {
        if (tiles->count < tiles->rects.size()) return true;
        SyncDepthTwin(*depth); // the list is full
    }
    const u64 version = depth->write_version.load(std::memory_order_relaxed);
    return version != 0 && version >= own;
}

/// PERF-GT7-734: after the dispatch (ShadowTileReady said yes).
void NativeRenderer::NoteShadowTile(const Native::ImageEntry& color, const vk::Rect2D& rect) {
    Native::ImageEntry* const depth = DepthTwinOf(color);
    ShadowTiles* tiles = nullptr;
    for (auto& one : shadow_tiles) {
        if (one.color == &color) tiles = &one;
    }
    for (auto& one : shadow_tiles) {
        if (!tiles && one.count == 0) tiles = &one;
    }
    if (!tiles) { // four other maps wait: one of them now
        tiles = &shadow_tiles[0];
        SyncDepthTwin(*tiles->depth);
        tiles->count = 0;
    }
    if (tiles->color != &color || tiles->depth != depth || depth->write_version.load(std::memory_order_relaxed) >= tiles->version) {
        tiles->count = 0; // the depth picture has had them
    }
    tiles->color = &color;
    tiles->depth = depth;
    tiles->version = color.write_version.load(std::memory_order_relaxed);
    tiles->uploads = color.total_uploads.load(std::memory_order_relaxed);
    for (u32 i = 0; i < tiles->count; ++i) {
        if (tiles->rects[i] == rect) return;
    }
    tiles->rects[tiles->count++] = rect;
}

void NativeRenderer::CarryShadowTiles(Native::ImageEntry& depth, Native::ImageEntry& color, ShadowTiles& tiles) {
    const u32 texel = std::max<u32>(depth.info.num_bits / 8, 1);
    boost::container::small_vector<vk::BufferImageCopy, 4> from, into;
    u64 offset = 0;
    for (u32 i = 0; i < tiles.count; ++i) {
        const vk::Rect2D& rect = tiles.rects[i];
        vk::BufferImageCopy copy{
            .bufferOffset = offset,
            .imageSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor, .mipLevel = 0, .baseArrayLayer = 0, .layerCount = 1},
            .imageOffset = {rect.offset.x, rect.offset.y, 0},
            .imageExtent = {rect.extent.width, rect.extent.height, 1},
        };
        from.push_back(copy);
        copy.imageSubresource.aspectMask = vk::ImageAspectFlagBits::eDepth;
        into.push_back(copy);
        offset += (u64(rect.extent.width) * rect.extent.height * texel + 15) & ~u64{15};
    }
    auto staging = device->CreateBuffer({.size = offset,
                                         .usage = Native::Rhi::BufferUsageTransferSrc | Native::Rhi::BufferUsageTransferDst,
                                         .memory = Native::Rhi::MemoryKind::DeviceLocal,
                                         .name = "native shadow tile copy"});
    if (!staging) return; // the tiles wait for the next use
    Stream& s = Begin();
    ApplyRewrite(depth);
    const std::array<const Native::ImageEntry*, 2> both{&depth, &color};
    PrepareImages(std::span<const Native::ImageEntry* const>{both});
    GlobalBarrier(); // the tiles are written
    const vk::Buffer buffer{Handle<VkBuffer_T>(staging->NativeHandle())};
    s.cmd.copyImageToBuffer(vk::Image{Handle<VkImage_T>(color.image->NativeHandle())}, vk::ImageLayout::eGeneral, buffer, from);
    GlobalBarrier();
    s.cmd.copyBufferToImage(buffer, vk::Image{Handle<VkImage_T>(depth.image->NativeHandle())}, vk::ImageLayout::eGeneral, into);
    s.keep.push_back(std::move(staging));
    s.written.Add(&depth, s.hud);
    ++s.commands;
    WrittenSubresources(&depth, 0, nullptr); // newer than the R16 picture, which is old outside its tiles
    tiles.count = 0;
    CountShadowCarry(true, true, offset, frame);
}

Native::ImageEntry* NativeRenderer::DepthTwinOf(const Native::ImageEntry& entry, u32* candidates) {
    const auto& info = entry.info;
    return registry->FindExisting(info.guest_address, [&](const Native::ImageEntry& other) {
        const auto& o = other.info;
        const bool fits = &other != &entry && !other.from_cpu && other.image &&
               o.props.is_depth != info.props.is_depth && !o.props.has_stencil &&
               o.num_samples == 1 && o.num_bits == info.num_bits &&
               o.size.width == info.size.width && o.size.height == info.size.height &&
               o.resources.levels == info.resources.levels &&
               o.resources.layers == info.resources.layers && o.type == info.type &&
               (o.props.is_depth || LiverpoolToVK::IsFormatDepthCompatible(o.pixel_format));
        if (fits && candidates) ++*candidates;
        return fits;
    });
}

void NativeRenderer::SyncDepthTwin(Native::ImageEntry& entry) {
    // FIX-212: on the PS4 a depth buffer and a colour picture of its layout at its address are
    // the same memory. GT7 double-buffers its 5120x5120 static shadow map (D16 at 0x2900000000
    // and 0x2920000000): each frame a compute pass reprojects the last map into the other
    // through an R16 storage image, then draws a few tiles into it as a depth buffer and samples
    // it the next frame. The stores went into an R16 image of their own; the depth buffer, made
    // from memory (which never holds what the GPU wrote), stayed zero, so one map in two put the
    // whole scene in shadow: the flickering dark band at Alsace. Vulkan copies no colour image
    // into a depth one, so the picture goes through a buffer.
    static constinit Common::ReadOnce<bool> on_once;
    const bool on = on_once([] {
        const char* env = std::getenv("SHADGT_NATIVE_DEPTH_TWINS");
        return !(env && env[0] == '0');
    });
    const auto& info = entry.info;
    if (!on || entry.from_cpu || !entry.image || info.num_samples != 1 ||
        info.props.has_stencil ||
        (!info.props.is_depth && !LiverpoolToVK::IsFormatDepthCompatible(info.pixel_format)) ||
        !entry.possible_depth_twin.load(std::memory_order_acquire)) {
        return;
    }
    // PERF-GT7-765: the lookup took the shard's shared lock and walked its map for each bound target: 2.6 % of the
    // recorder in the pack at High Speed Ring. What it finds changes only with the registry's generation (a picture
    // made, dropped or reused).
    static const bool remembered = [] {
        const char* env = std::getenv("SHADGT_TWIN_MEMO");
        return !(env && env[0] == '0');
    }();
    Native::ImageEntry* twin;
    const u64 generation_now = registry->Generation();
    if (remembered && generation_now != 0 && entry.twin_generation == generation_now) {
        twin = entry.twin_seen;
    } else {
        u32 candidates = 0;
        twin = DepthTwinOf(entry, &candidates);
        entry.twin_seen = twin;
        entry.twin_generation = candidates <= 1 ? generation_now : 0;
    }
    if (!twin) {
        return;
    }
    if (!tile_dispatch && !info.props.is_depth && PendingTiles(entry)) {
        SyncDepthTwin(*twin); // PERF-GT7-734: the tiles into the depth picture, then all of it back
    }
    const u64 version = twin->write_version.load(std::memory_order_relaxed);
    if (version == 0 || version <= entry.write_version.load(std::memory_order_relaxed)) {
        return;
    }
    if (entry.image->Desc().width != twin->image->Desc().width) { // GFX-GT7-454: a copy would fill a corner; what is there stays
        if (!g_far_shadow.off.exchange(true)) {
            std::fprintf(stderr, "[gt7] the shadow map %ux%u is carried over: maps made from now on keep the game's size\n",
                         info.size.width, info.size.height);
        }
        return;
    }
    if (tile_dispatch && !info.props.is_depth && DepthTwinOf(*twin) == &entry) {
        return; // PERF-GT7-734: the dispatch writes its tile and reads nothing of this picture
    }
    if (ShadowTiles* const tiles = info.props.is_depth ? PendingTiles(*twin) : nullptr) { // PERF-GT7-734
        ApplyRewrite(*twin);
        if (tiles->depth == &entry && tiles->version == twin->write_version.load(std::memory_order_relaxed) &&
            tiles->uploads == twin->total_uploads.load(std::memory_order_relaxed) &&
            !twin->needs_upload.load(std::memory_order_relaxed) && twin->rewrite == Native::ImageEntry::Rewrite::None) {
            CarryShadowTiles(entry, *twin, *tiles);
            return;
        }
        tiles->count = 0;
        if (!g_shadow_tiles_off.exchange(true)) {
            std::fprintf(stderr, "[vr] SHADGT_VR_SHADOW_TILE: something else wrote the shadow map; it is copied whole from now on\n");
        }
    }
    const u32 texel = std::max<u32>(info.num_bits / 8, 1);
    const u32 mips = std::max<u32>(info.resources.levels, 1);
    const u32 layers = std::max<u32>(info.resources.layers, 1);
    const auto aspect = [](const Native::ImageEntry& e) {
        return e.info.props.is_depth ? vk::ImageAspectFlagBits::eDepth
                                     : vk::ImageAspectFlagBits::eColor;
    };
    boost::container::small_vector<vk::BufferImageCopy, 16> from, into;
    u64 offset = 0;
    for (u32 m = 0; m < mips; ++m) {
        const u32 width = std::max(info.size.width >> m, 1u);
        const u32 height = std::max(info.size.height >> m, 1u);
        vk::BufferImageCopy copy{
            .bufferOffset = offset,
            .imageSubresource{.mipLevel = m, .baseArrayLayer = 0, .layerCount = layers},
            .imageExtent = {width, height, 1},
        };
        copy.imageSubresource.aspectMask = aspect(*twin);
        from.push_back(copy);
        copy.imageSubresource.aspectMask = aspect(entry);
        into.push_back(copy);
        offset += u64(width) * height * layers * texel;
    }
    auto staging = device->CreateBuffer({.size = offset,
                                         .usage = Native::Rhi::BufferUsageTransferSrc |
                                                  Native::Rhi::BufferUsageTransferDst,
                                         .memory = Native::Rhi::MemoryKind::DeviceLocal,
                                         .name = "native depth twin copy"});
    if (!staging) {
        return;
    }
    Stream& s = Begin();
    ApplyRewrite(*twin);
    ApplyRewrite(entry);
    // Their own uploads first (a new target starts with what memory holds, NAT-127).
    const std::array<const Native::ImageEntry*, 2> both{&entry, twin};
    PrepareImages(std::span<const Native::ImageEntry* const>{both});
    GlobalBarrier(); // the twin's picture is written
    const vk::Buffer buffer{Handle<VkBuffer_T>(staging->NativeHandle())};
    s.cmd.copyImageToBuffer(vk::Image{Handle<VkImage_T>(twin->image->NativeHandle())},
                            vk::ImageLayout::eGeneral, buffer, from);
    GlobalBarrier();
    s.cmd.copyBufferToImage(buffer, vk::Image{Handle<VkImage_T>(entry.image->NativeHandle())},
                            vk::ImageLayout::eGeneral, into);
    s.keep.push_back(std::move(staging)); // freed once the GPU ran this list
    s.written.Add(&entry, s.hud);          // read after the next barrier
    ++s.commands;
    WrittenSubresources(&entry, version, nullptr);
    if (ShadowTileMode() != 0) { // PERF-GT7-734
        if (ShadowTiles* const tiles = PendingTiles(info.props.is_depth ? *twin : entry)) tiles->count = 0;
        CountShadowCarry(info.props.is_depth, false, offset, frame);
    }
    static std::atomic<u32> logged{};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 40) {
        LOG_INFO(Render_Vulkan, "FIX-212: {} {:#x} {}x{} {} <- {} {} (version {}, frame {})",
                 info.props.is_depth ? "depth" : "colour", info.guest_address, info.size.width,
                 info.size.height, vk::to_string(info.pixel_format),
                 twin->info.props.is_depth ? "depth" : "colour",
                 vk::to_string(twin->info.pixel_format), version, frame);
    }
}

bool NativeRenderer::PartSyncOn() {
    static constinit Common::ReadOnce<bool> on_once;
    const bool on = on_once([] {
        const char* env = std::getenv("SHADGT_NATIVE_PART_SYNC"); // FIX-210 off: =0
        return !(env && env[0] == '0');
    });
    return on;
}

void NativeRenderer::SyncPartFromWholes(Native::ImageEntry& part, const DrawnRange& range) {
    // FIX-210: on the PS4 a target that is mips or layers of a larger one (FIX-197) is the same
    // memory, and what other work wrote into the larger one is in the part when the part is
    // drawn into. GT7 draws its reflection probes' mips 1-8 into 18-layer targets through a
    // 12-layer view, the six layers it draws picked by the vertex data; the other six belong to
    // a probe its compute filter writes in the cube array. Copied back as the view drawn
    // (FIX-208), those never-drawn layers blanked that probe's mips 1-8, and the cockpit and the
    // crowd it lights were black two frames in three. The subresources of the view that the
    // larger target holds newer pictures for are copied into the part first.
    const auto eligible = [](const Native::ImageEntry& e) {
        return e.image && std::max<u32>(e.info.resources.levels, 1) <= 16 &&
               std::max<u32>(e.info.resources.layers, 1) <= 64 &&
               e.info.type != AmdGpu::ImageType::Color3D;
    };
    if (!PartSyncOn() || !SubVersionsOn() || part.from_cpu || range.mips == 0 ||
        !eligible(part)) {
        return;
    }
    struct Whole {
        Native::ImageEntry* entry;
        Native::SourcePlace place;
    };
    boost::container::small_vector<Whole, 2> wholes;
    {
        boost::container::small_vector<Native::ImageEntry*, 4> dependents;
        {
            std::scoped_lock lock{part.sources_mutex};
            dependents.assign(part.dependents.begin(), part.dependents.end());
        }
        for (auto* dependent : dependents) {
            if (dependent->from_cpu || dependent->reused.load(std::memory_order_relaxed) ||
                !eligible(*dependent)) {
                continue;
            }
            // PERF-GT7-869: a level's own target is made of the texture its level is drawn into, not the other way round.
            if (dependent->drawn_in_place && part.info.resources.levels > 1 && dependent->info.resources.levels <= 1) continue;
            std::scoped_lock lock{dependent->sources_mutex};
            for (const auto& link : dependent->sources) {
                if (link.source == &part) {
                    wholes.push_back({dependent, link.place});
                    break;
                }
            }
        }
    }
    for (const auto& [whole, place] : wholes) {
        if (range.mip < u32(place.src_mip)) {
            continue;
        }
        const u32 whole_mip = u32(place.mip) + (range.mip - u32(place.src_mip));
        if (whole_mip >= std::min<u32>(std::max<u32>(whole->info.resources.levels, 1),
                                       std::max<u32>(whole->image->Desc().mips, 1u))) {
            continue;
        }
        RefreshSources(*whole); // its other parts' newer pictures first
        auto& held = held_versions[whole];
        const u32 part_layers = std::min<u32>(std::max<u32>(part.info.resources.layers, 1),
                                              std::max<u32>(part.image->Desc().layers, 1u));
        const u32 whole_layers = std::min<u32>(std::max<u32>(whole->info.resources.layers, 1),
                                               std::max<u32>(whole->image->Desc().layers, 1u));
        struct Run {
            u32 part_layer;
            u32 whole_layer;
            u32 count;
        };
        boost::container::small_vector<Run, 4> runs;
        boost::container::small_vector<std::pair<u32, u64>, 32> taken; // part layer, version
        const u32 last = std::min<u32>(u32(range.layer) + std::max<u32>(range.layers, 1),
                                       part_layers);
        for (u32 layer = range.layer; layer < last; ++layer) {
            if (layer < u32(place.src_layer)) {
                continue;
            }
            const u32 whole_layer = u32(place.layer) + (layer - u32(place.src_layer));
            if (whole_layer >= whole_layers) {
                break;
            }
            // What the whole holds there: its own drawing, or the newest part copied in.
            const auto copied = held.find((whole_mip << 16) | whole_layer);
            const u64 version = std::max(SubVersion(*whole, whole_mip, whole_layer),
                                         copied != held.end() ? copied->second : u64{0});
            if (version <= SubVersion(part, range.mip, layer)) {
                continue;
            }
            if (!runs.empty() && runs.back().part_layer + runs.back().count == layer &&
                runs.back().whole_layer + runs.back().count == whole_layer) {
                ++runs.back().count;
            } else {
                runs.push_back({layer, whole_layer, 1});
            }
            taken.emplace_back(layer, version);
        }
        if (runs.empty()) {
            continue;
        }
        Stream& s = Begin();
        GlobalBarrier(); // the whole's pictures are written
        const u32 width = std::min(std::max(part.info.size.width >> range.mip, 1u),
                                   std::max(whole->info.size.width >> whole_mip, 1u));
        const u32 height = std::min(std::max(part.info.size.height >> range.mip, 1u),
                                    std::max(whole->info.size.height >> whole_mip, 1u));
        for (const auto& run : runs) {
            const vk::ImageCopy region{
                .srcSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor,
                                .mipLevel = whole_mip,
                                .baseArrayLayer = run.whole_layer,
                                .layerCount = run.count},
                .srcOffset = {0, 0, 0},
                .dstSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor,
                                .mipLevel = range.mip,
                                .baseArrayLayer = run.part_layer,
                                .layerCount = run.count},
                .dstOffset = {0, 0, 0},
                .extent = {width, height, 1},
            };
            CmdBuf{s.cmd}.copyImage(vk::Image{Handle<VkImage_T>(whole->image->NativeHandle())},
                                    vk::ImageLayout::eGeneral,
                                    vk::Image{Handle<VkImage_T>(part.image->NativeHandle())},
                                    vk::ImageLayout::eGeneral, region);
        }
        GlobalBarrier(); // before the draw writes the part
        {
            // The part holds those pictures now, as new as the whole's: copied back only once
            // drawn again.
            std::scoped_lock lock{part.sources_mutex};
            const u32 mips = std::max<u32>(part.info.resources.levels, 1);
            const u32 layers = std::max<u32>(part.info.resources.layers, 1);
            auto& subs = part.sub_versions;
            if (subs.empty()) {
                subs.assign(size_t(mips) * layers,
                            part.write_version.load(std::memory_order_relaxed));
            }
            for (const auto& [layer, version] : taken) {
                const size_t at = size_t(range.mip) * layers + layer;
                if (at < subs.size()) {
                    subs[at] = version;
                }
            }
        }
        stats.source_copies += runs.size();
        ++s.commands;
        static std::atomic<u32> logged{};
        if (logged++ < 8 || SeqTraced(&part)) {
            LOG_INFO(Render_Vulkan, "FIX-210: target {:#x} {}x{} mip {} layers {}+{} takes {} "
                     "layers of target {:#x} mip {} first (frame {})", part.info.guest_address,
                     part.info.size.width, part.info.size.height, range.mip, range.layer,
                     range.layers, taken.size(), whole->info.guest_address, whole_mip, frame);
        }
    }
}

VAddr NativeRenderer::DiagWritesAt() {
    static const VAddr at = [] {
        const char* env = Common::DiagEnv("SHADGT_DIAG_WRITES_AT");
        return env && *env ? VAddr(std::strtoull(env, nullptr, 16)) : VAddr{0};
    }();
    return at;
}

bool NativeRenderer::DiagFrame() const {
    // DIAG-178 (SHADGT_DIAG_WRITES_AT=<hex address>, SHADGT_DIAG_WRITES_FRAME=<frame>, 2500 if not
    // given): one frame's work touching the address, in order, up to 300 lines.
    static const u64 at_frame = [] {
        const char* env = Common::DiagEnv("SHADGT_DIAG_WRITES_FRAME");
        return env && *env ? u64(std::strtoull(env, nullptr, 0)) : u64{2500};
    }();
    return DiagWritesAt() != 0 && frame >= at_frame && diag_lines < 300;
}

void NativeRenderer::DiagWrites(const Targets* targets, const DrawBindings& b) {
    if (!DiagFrame()) {
        return;
    }
    const VAddr at = DiagWritesAt();
    // SHADGT_DIAG_PROGRAM=<hex hash>: that program's work too, wherever it draws.
    static const std::string program = [] {
        const char* env = Common::DiagEnv("SHADGT_DIAG_PROGRAM");
        return env && *env ? std::string{env} : std::string{};
    }();
    const bool by_program = !program.empty() && diag_what.find(program) != std::string::npos;
    const auto covers = [&](const Native::ImageEntry* e) {
        return e && (by_program || (e->info.guest_address <= at &&
                                    at < e->info.guest_address +
                                             std::max<u64>(e->info.guest_size, 1)));
    };
    const auto describe = [](const Native::ImageEntry* e) {
        return fmt::format("{:#x} {}x{}p{} {} mips {} layers {}{}", e->info.guest_address,
                           e->info.size.width, e->info.size.height, e->info.pitch,
                           vk::to_string(e->info.pixel_format), e->info.resources.levels,
                           e->info.resources.layers, e->from_cpu ? " (texture)" : "");
    };
    std::string text;
    if (targets) {
        for (const auto* color : targets->colors) {
            if (covers(color)) {
                text += " draws into " + describe(color) +
                        fmt::format(" (version {})", color->write_version.load());
            }
        }
        if (covers(targets->depth)) {
            text += " depth " + describe(targets->depth);
        }
    }
    for (const auto* stored : b.stored) {
        if (covers(stored)) {
            text += " stores " + describe(stored);
        }
    }
    for (const auto& [address, size] : b.gpu_writes) {
        if (address <= at && at < address + size) {
            text += fmt::format(" writes buffer {:#x}+{:#x}", address, size);
        }
    }
    const bool writes = !text.empty();
    for (const auto* sampled : b.sampled) {
        if (covers(sampled)) {
            text += " samples " + describe(sampled);
        }
    }
    // Reads alone: the first 20 lines only.
    static u32 read_lines = 0;
    if (!writes && !text.empty() && ++read_lines > 20) {
        return;
    }
    if (!text.empty()) {
        ++diag_lines;
        if (targets) {
            // How it draws: primitive, count, blend of MRT0, viewport, scissor.
            const auto& regs = r.liverpool->DrawRegs();
            const auto& blend = regs.blend_control[0];
            const auto& vp = regs.viewports[0];
            text += fmt::format(" | prim {} count {} blend {} src {} func {} dst {} mask {:#x} "
                                "vp {}x{} at {},{} scissor {},{}-{},{}",
                                u32(regs.primitive_type), regs.num_indices, u32(blend.enable),
                                u32(blend.color_src_factor), u32(blend.color_func),
                                u32(blend.color_dst_factor), regs.color_target_mask.raw,
                                vp.xscale * 2, -vp.yscale * 2, vp.xoffset - vp.xscale,
                                vp.yoffset + vp.yscale, regs.screen_scissor.top_left_x,
                                regs.screen_scissor.top_left_y, regs.screen_scissor.bottom_right_x,
                                regs.screen_scissor.bottom_right_y);
        }
        LOG_WARNING(Render_Vulkan, "DIAG-178: frame {} {} {}:{}", frame,
                    targets ? "draw" : "dispatch", diag_what, text);
    }
}

void NativeRenderer::VerifyNotedWrites(const Targets& targets) {
    // FEAT-SGT-089, the verify phase: noted again, these writes would change nothing but clocks.
    const Stream& s = Ctx().stream;
    bool noted = true;
    const auto look = [&](const Native::ImageEntry* entry) {
        if (!entry) return;
        auto* target = const_cast<Native::ImageEntry*>(entry);
        noted = noted && s.written.Contains(entry, s.hud) && s.attach_dirty.Contains(entry, s.hud) &&
                target->write_version.load(std::memory_order_relaxed) != 0 &&
                target->written_frame.load(std::memory_order_relaxed) == frame &&
                target->rewrite == Native::ImageEntry::Rewrite::None;
        std::scoped_lock lock{target->sources_mutex};
        for (const auto* texture : target->dependents) {
            noted = noted && texture->sources_dirty.load(std::memory_order_relaxed);
        }
    };
    for (const auto* entry : targets.colors) look(entry);
    look(targets.depth);
    Native::MemoCount(Native::MemoPassVerified);
    if (!noted) {
        Native::MemoCount(Native::MemoPassDiffered);
        static std::atomic<u32> logged{0};
        if (logged.fetch_add(1, std::memory_order_relaxed) < 20) {
            LOG_WARNING(Render_Vulkan, "FEAT-SGT-089: a draw's writes into {:#x} were not all noted",
                        targets.colors[0] ? targets.colors[0]->info.guest_address
                        : targets.depth   ? targets.depth->info.guest_address
                                          : 0);
        }
    }
}

void NativeRenderer::NoteWrites(const Targets* targets, const DrawBindings& b, bool depth_only_read) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::NoteWrites}; // DIAG-SGT-023
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-470
    DiagWrites(targets, b);               // DIAG-178 (diagnosis)
    NoteProgramTextureWrites(targets, b); // DIAG-185 (diagnosis)
    if (WriteHistoryOn()) {
        // DIAG-187 (diagnosis)
        if (targets) {
            for (const auto* color : targets->colors) {
                if (color) {
                    NoteHistory(color->info.guest_address, color->info.guest_size, 0,
                                history_program);
                }
            }
            if (targets->depth) {
                NoteHistory(targets->depth->info.guest_address, targets->depth->info.guest_size,
                            1, history_program);
            }
        }
        for (const auto* stored : b.stored) {
            if (stored) {
                NoteHistory(stored->info.guest_address, stored->info.guest_size, 2,
                            history_program);
            }
        }
        for (const auto& [address, size] : b.gpu_writes) {
            NoteHistory(address, size, 3, history_program);
        }
    }
#endif
    Stream& s = Ctx().stream;
    const auto note = [&](const Native::ImageEntry* entry, const DrawnRange* range = nullptr, bool part = false) {
        if (range && range->mips != 0) {
            WrittenRange(entry, *range); // FIX-208: only the mips and layers drawn
        } else {
            Written(entry);
        }
        if (entry && r.FrameDumpCollecting() &&
            std::ranges::find(dump_entries, entry) == dump_entries.end()) {
            dump_entries.push_back(entry); // NAT-116
        }
        // PERF-SGT-466
        if (s.written.Add(entry, s.hud) && !part) {
            registry->ForgetFillHistory(entry->info.guest_address, entry->info.guest_size, entry);
        }
    };
    // NAT-112: small pictures go back to guest memory. FIX-GTS-001: untiled ones up to 256 KB,
    // as in the old renderer (TextureCache::ShouldReadBack): GT Sport draws a new save's car
    // thumbnail into a 448x126 linear target (225 KB) that its CPU PNG-encodes; with 64 KB the
    // encoder saw empty memory and the thumbnail was saved black for good.
    // FIX-GTS-006: untiled targets in the CPU-mapped range (0xf0'0000'0000 and up) up to 16 MB:
    // GT Sport draws a Scapes photo into 1920x540 linear targets (8 MB) and its preview into a
    // 320x167 one there, then its CPU JPEG-encodes them; not written back, photos saved black.
    // FIX-SGT-309: GT7's Used Cars card photo is a 360x203 colour target (292,320 B at RGBA8) that
    // the game renders once, reads back and JPEG-encodes into used.jpg; neither 64 KB (tiled) nor
    // 256 KB (linear) let a picture that size go back, so the game read empty memory, saw no
    // thumbnail and every card kept its grey 128,128,128 plate. Pictures up to this size are
    // written back; larger ones keep the old limits.
    constexpr u64 kCarThumbnailWriteback = 512_KB;
    const auto writeback_size = [](const Native::ImageEntry& entry) -> u64 {
        if (entry.info.props.is_tiled) {
            return entry.info.guest_size <= kCarThumbnailWriteback ? kCarThumbnailWriteback : 64_KB;
        }
        return entry.info.guest_address >= 0xf000000000ULL ? 16_MB : kCarThumbnailWriteback;
    };
    static const bool extra_cpu_writebacks = [] {
        const char* env = std::getenv("SHADGT_NATIVE_WRITEBACK_CPU");
        return !(env && env[0] == '0');
    }();
    for (const auto* entry : b.sampled) {
        s.read.Add(entry, s.hud); // NAT-140
    }
    if (targets && WritesAlreadyNoted(*targets)) { // FEAT-SGT-089
        Native::MemoCount(Native::MemoNoteKept);
        if (Native::g_setup_verify.load(std::memory_order_relaxed)) {
            VerifyNotedWrites(*targets);
        }
    } else if (targets) {
        SetupClock clock{Ctx().setup_timed, Native::MemoSetupTargetTicks};
        Native::MemoCount(Native::MemoNoteMade);
        bool each_draw = false; // a target goes back to guest memory: looked at at every draw
        const auto attached = [&](const Native::ImageEntry* entry) {
            s.attach_dirty.Add(entry, s.hud); // NAT-140
        };
        for (const auto* entry : targets->colors) {
            attached(entry);
        }
        if (!depth_only_read) attached(targets->depth);
        for (size_t cb = 0; cb < targets->colors.size(); ++cb) {
            const auto* entry = targets->colors[cb];
            if (targets->level) {
                // PERF-GT7-869: this level only, as for PERF-GT7-867's below. Nothing of it goes back to guest memory.
                auto& run = s.level_run;
                if (run.epoch != s.written.epoch) run.entries.clear(), run.epoch = s.written.epoch;
                if (!s.written.Contains(entry, s.hud)) run.entries.push_back(entry);
                note(entry, &targets->color_ranges[cb], true);
                registry->ForgetFillHistory(targets->level->info.guest_address, targets->level->info.guest_size, entry);
                break;
            }
            note(entry, &targets->color_ranges[cb]);
            if (entry && entry->info.num_samples == 1) {
                const u64 size = entry->info.guest_size;
                const auto initial = Native::ClassifyHighCpuWriteback(entry->info.guest_address,
                    size, NativeInplaceFrom(), 0, 0, extra_cpu_writebacks, writeback_size(*entry));
                each_draw |= initial == Native::HighCpuWriteback::Admit ||
                             initial == Native::HighCpuWriteback::OverLimit;
                if (initial == Native::HighCpuWriteback::Existing) {
                    each_draw |= QueueWriteback(entry); // Preserve all pre-existing GTS cases.
                } else if (initial == Native::HighCpuWriteback::Admit &&
                           std::ranges::find(writebacks, entry) == writebacks.end()) {
                    auto* direct = r.buffer_cache.GetDirectMemory();
                    if (!direct || !direct->EnsureImported(entry->info.guest_address, size) ||
                        !direct->PlanLeasedParts(entry->info.guest_address, size, 4, 4)) continue;
                    const u64 budget = r.instance.GetTotalMemoryBudget();
                    u64 usage = budget ? r.instance.GetDeviceMemoryUsage() : 0;
                    // Pending downloads have not allocated their scatter/batch
                    // scratch yet; reserve their worst-case GPU footprint too.
                    if (budget) for (const auto* pending : writebacks) {
                        const u64 bytes = pending->info.guest_size;
                        if (bytes > (budget - std::min(usage, budget)) / 3) {
                            usage = budget;
                            break;
                        }
                        usage += bytes * 3;
                    }
                    if (Native::ClassifyHighCpuWriteback(entry->info.guest_address, size,
                            NativeInplaceFrom(), budget, usage, true) == Native::HighCpuWriteback::Admit) {
                        QueueWriteback(entry);
                    }
                } else if (initial == Native::HighCpuWriteback::OverLimit &&
                           size <= ~u64{0} - entry->info.guest_address &&
                           std::ranges::find(writebacks, entry) == writebacks.end()) {
                    // Large plain linear images can be written directly into
                    // leased views in bounded row rectangles, without a full-image scratch.
                    try {
                        auto* direct = r.buffer_cache.GetDirectMemory();
                        if (direct && direct->EnsureImported(entry->info.guest_address, size)) {
                            auto parts = direct->PlanLeasedParts(entry->info.guest_address, size, 4, 4);
                            std::vector<Native::LinearDownloadCopy> copies;
                            if (parts && !entry->reused.load(std::memory_order_acquire) &&
                                PlanDirectLinearDownload(*entry, *parts, copies)) {
                                auto pending = std::make_shared<PendingLinearDownload>();
                                pending->imports = std::move(*parts);
                                pending->copies = std::move(copies);
                                pending_linear_downloads.insert_or_assign(entry, std::move(pending));
                                QueueWriteback(entry);
                            }
                        }
                    } catch (...) {
                        // Keep the prior behavior when a plan cannot be prepared.
                    }
                }
            }
        }
        if (!depth_only_read) note(targets->depth); // PERF-GT7-426: attached for reading, nothing stored
        KeepPass(*targets, !each_draw && !depth_only_read && !targets->level); // FEAT-SGT-089 (only a pass whose writes were all noted)
    }
    for (size_t i = 0; i < b.stored.size(); ++i) {
        const auto* entry = b.stored[i];
        const auto part = std::ranges::find(b.cube_parts, s32(i), &CubePart::stored);
        if (part != b.cube_parts.end()) {
            // PERF-GT7-867: this level and face only. Over the whole cube the fills forgotten would take the picture its
            // faces are drawn into along (ForgetFillHistory). Neither it nor the small picture goes back to guest memory.
            note(entry, &part->range, true);
            const auto& level = entry->info.mips_layout[part->range.mip];
            const u64 face = level.size / std::max<u32>(entry->info.resources.layers, 1);
            registry->ForgetFillHistory(entry->info.guest_address + level.offset + face * part->range.layer, face, entry);
            continue;
        }
        note(entry);
        // FIX-GTS-006: the photo is a color target; stored images keep the 256 KB limit.
        if (entry->info.guest_size <= std::min<u64>(writeback_size(*entry), 256_KB) &&
            entry->info.num_samples == 1 &&
            !entry->info.props.is_depth) {
            QueueWriteback(entry);
        }
    }
    s.buffers_written |= b.writes_buffers;
    if (b.region_writeback) RecordRegionWriteback(b.region_writeback);
    // NAT-119: images the shader overwrote in memory are uploaded again (after this work, in
    // GPU order: the next PrepareImages records the uploads behind a barrier).
    PartClock part{targets ? nullptr : &stats.dispatch_note_ns[1]}; // DIAG-GT7-004
    for (const auto& [address, size] : b.gpu_writes) {
        if (b.fill_pattern && address == b.fill_address) {
            GpuWrote(address, std::min(size, b.fill_size), &*b.fill_pattern, true); // NAT-120
        } else {
            GpuWrote(address, size, nullptr, false); // NAT-129: what the shader may write
        }
    }
}

} // namespace Vulkan
