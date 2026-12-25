// REFACTOR-SGT-308: NativeRenderer's GPU fills, rewrites and dispatches, moved from vk_rasterizer_native.cpp.
#include "ryty_gpu/native/cascade_side.h"
#include "ryty_gpu/ryty_vr.h"
#include "ryty_gpu/ryty_vr_ab.h"
#include "ryty_gpu/ryty_vr_times.h"
#include "video_core/renderer_vulkan/vk_async_compute.h"
#include "ryty_gpu/ryty_vr_programs.h"
#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"
#include "video_core/renderer_vulkan/cull_watch.h"
#include "video_core/renderer_vulkan/cube_in_place.h"

namespace Vulkan {

namespace {

/// PERF-GT7-734 (SHADGT_VR_SKY_HALF): GT7's program a39432c1 makes the sky as a cube of 64 texels (8x8x6 groups, one
/// dispatch) and then as one of 512 (64x64x1 groups, face by face); two sets take turns. The small cube is always made.
/// Of the big one every second round rests, counted for each picture by itself, so both sets stay as fresh as each other.
/// The first 150 rounds after a break are all made (a new track or time of day).
bool SkyRoundRests(u32 x, u32 y, u32 z, VAddr address, bool empty, u64 frame) {
    struct Cube {
        VAddr address = 0;
        u64 serial = 0, rounds = 0, seen = 0, made = 0;
        bool rests = false;
    };
    static std::array<Cube, 4> cubes{};
    static u64 serial = 1;
    if (z == 6) ++serial;
    if (x != 64 || y != 64 || z != 1) return false;
    auto cube = std::ranges::find(cubes, address, &Cube::address);
    if (cube == cubes.end()) {
        cube = std::ranges::min_element(cubes, {}, &Cube::seen);
        *cube = {.address = address};
    }
    if (frame > cube->seen + 8) cube->rounds = 0;
    cube->seen = frame;
    if (cube->serial != serial) {
        cube->serial = serial;
        if (empty) cube->rounds = 0; // the picture was made anew at this address
        cube->rests = ++cube->rounds > 150 && (cube->rounds & 1) != 0;
    }
    if (frame > cube->made + 8) cube->rests = false; // never old for long, whatever the order
    if (!cube->rests) cube->made = frame;
    return cube->rests;
}

/// PERF-GT7-734: GT7's d4886db6 writes one tile of the circuit's shadow map: 8x8 texels a group from the corner in
/// words 0x24 and 0x25 on, every texel of it, and reads nothing of that picture (its GCN code, read 2026-12-22).
constexpr u64 ShadowTileProgram = 0xd4886db6;

/// The tile, or none if anything is not as expected.
std::optional<vk::Rect2D> ShadowTileOf(const Shader::Info& cs, const Native::ImageEntry& target, u32 groups_x, u32 groups_y) {
    const auto& words = cs.flattened_ud_buf;
    const auto& info = target.info;
    if (words.size() <= 0x25 || info.props.is_depth || info.num_bits != 16 || info.num_samples != 1 ||
        info.resources.levels > 1 || info.resources.layers > 1 || !target.image || target.image->Desc().width != info.size.width ||
        ((u64(words[25] & 0x3f) << 32 | words[24]) << 8) != info.guest_address) {
        return std::nullopt;
    }
    const u32 x = words[0x24], y = words[0x25];
    if (x >= info.size.width || y >= info.size.height || groups_x == 0 || groups_y == 0 || groups_x > 2048 || groups_y > 2048) {
        return std::nullopt;
    }
    return vk::Rect2D{{s32(x), s32(y)}, {std::min(groups_x * 8, info.size.width - x), std::min(groups_y * 8, info.size.height - y)}};
}

/// PERF-GT7-758 (SHADGT_VR_SKY_FACES=0 off): the face of the sky cube a dispatch of a39432c1 stores: its only store goes to
/// (x, y, group z + word 197 of the constants at s0). None if anything is not as expected.
template <typename Mapped>
std::optional<u32> SkyFaceOf(const Shader::Info& cs, u32 groups_z, Mapped&& mapped) {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_VR_SKY_FACES");
        return !(env && env[0] == '0');
    }();
    const auto& words = cs.flattened_ud_buf;
    if (!on || cs.pgm_hash != 0xa39432c1 || groups_z != 1 || words.size() < 4) return std::nullopt;
    const VAddr at = (u64(words[1] & 0xfff) << 32 | words[0]) + 197 * 4;
    const bool known = std::ranges::any_of(cs.buffers, [&](const auto& desc) {
        if (desc.IsSpecial() || desc.is_written) return false;
        const auto sharp = desc.GetSharp(cs);
        return VAddr(sharp.base_address) + 197 * 4 == at && sharp.GetSize() >= 198 * 4;
    });
    if (!known || !mapped(at, 4)) return std::nullopt;
    float face;
    std::memcpy(&face, reinterpret_cast<const void*>(at), sizeof(face));
    if (!(face >= 0.0f && face < 6.0f)) return std::nullopt;
    return u32(face);
}

constexpr u64 GridLastProgram = 0xebdbf166;
struct SameTexelProgram {
    u64 program;
    u32 mip_word;
    u32 face_word;
    u32 probe_word;
    u32 faces;
    u32 fetch_image; ///< the descriptor read with texelFetch at the texel stored
    u32 store_image;
};
// PERF-GT7-121: 0x6cb79b73 is the same filter with three more words of user data before the mip,
// face and probe words (68, 69, 70): ~65 dispatches a frame in a rainy 20-car race at
// the Nurburgring, each alone between two global barriers (Nsight GPU trace of
// 2026-11-10: 2.4 of 31 ms of GPU work a frame). All its stored variants fetch cs_img3 at
// (x, y, [69] + 6 * [70]) of mip [68] and store that texel of cs_img4[[68]]; cs_img0 to 2 are
// sampled with textureLod; no buffer write, no atomic. The run rules above apply unchanged.
constexpr SameTexelProgram SameTexelPrograms[] = {{0xa8d4b6cd, 65, 66, 67, 6, 3, 4},
                                                  {0x6cb79b73, 68, 69, 70, 6, 3, 4},
                                                  // PERF-GT7-817: the same two in GT7 1.73 (the mip count of a probe shares a
                                                  // word with another value there; loads, pictures and stores are the same)
                                                  {0xa48a68ef, 65, 66, 67, 6, 3, 4},
                                                  {0x4b4e6dc4, 68, 69, 70, 6, 3, 4}};

bool IsSameTexelProgram(u64 program) {
    return std::ranges::find(SameTexelPrograms, program, &SameTexelProgram::program) !=
           std::end(SameTexelPrograms);
}
} // namespace


static std::optional<u64> SameTexelKey(const Shader::Info& cs,
                                       std::span<const Native::ImageEntry* const> entries) {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_NATIVE_SAME_TEXEL");
        return !(env && env[0] == '0');
    }();
    if (!on) {
        return std::nullopt;
    }
    const auto it = std::ranges::find(SameTexelPrograms, cs.pgm_hash, &SameTexelProgram::program);
    if (it == std::end(SameTexelPrograms)) {
        return std::nullopt;
    }
    const auto& words = cs.flattened_ud_buf;
    if (std::max({it->mip_word, it->face_word, it->probe_word}) >= words.size() ||
        std::max(it->fetch_image, it->store_image) >= cs.images.size() ||
        cs.images[it->store_image].mip_fallback_mode ==
            Shader::MipStorageFallbackMode::ConstantIndex) {
        return std::nullopt;
    }
    boost::container::small_vector<Native::SameTexelImage, 8> images;
    for (size_t i = 0; i < cs.images.size(); ++i) {
        const auto& desc = cs.images[i];
        const Native::ImageEntry* entry = i < entries.size() ? entries[i] : nullptr;
        Native::SameTexelImage& image = images.emplace_back();
        image.written = desc.is_written;
        if (!entry) {
            continue;
        }
        image.address = entry->info.guest_address;
        image.size = std::max<u64>(entry->info.guest_size, 1);
        if (i != it->fetch_image && i != it->store_image) {
            continue;
        }
        // The view as BindTextures asks for it, and the picture View keeps it in.
        const VideoCore::ImageViewInfo view{desc.GetSharp(cs), desc};
        const auto& picture = entry->image->Desc();
        image.base_level = view.range.base.level;
        image.base_layer = view.range.base.layer;
        image.layers = view.range.extent.layers;
        image.image_mips = std::max<u32>(picture.mips, 1);
        image.image_layers =
            picture.dim == Native::Rhi::ImageDim::D3 ? 1u : std::max<u32>(picture.layers, 1);
        image.level_per_binding =
            desc.mip_fallback_mode == Shader::MipStorageFallbackMode::DynamicIndex;
        image.levels = image.level_per_binding ? desc.NumBindings(cs) : view.range.extent.levels;
    }
    const u64 layer = u64(words[it->face_word]) + u64(it->faces) * words[it->probe_word];
    if (layer > ~u32{0}) {
        return std::nullopt;
    }
    return Native::SameTexelKey(images, it->fetch_image, it->store_image, words[it->mip_word],
                                u32(layer));
}

void NativeRenderer::GpuWrote(VAddr address, u64 size, const std::array<u32, 2>* pattern,
                              bool exact) {
    const u64 clock = ++write_clock; // NAT-148: when the memory was rewritten
    // PERF-GT7-909: a job beside the drawing doesn't end its pass, nor does a fill or copy the processor makes. If it writes where a target of
    // that pass lies, the next draw notes its writes anew. (While a lane is recorded the graphics list is the other stream.)
    if (auto& kept = in_async ? Ctx().async_stream.kept_pass : Ctx().stream.kept_pass; kept.registers != 0) {
        const auto meets = [&](const Native::ImageEntry* entry) {
            return entry && address < entry->info.guest_address + entry->info.guest_size && entry->info.guest_address < address + size;
        };
        if (kept.memo != Ctx().targets_memo.serial || Ctx().targets_memo.generation != registry->Generation() + unmap_generation.load(std::memory_order_relaxed) || meets(kept.depth) ||
            std::ranges::any_of(kept.colors, meets)) {
            kept.registers = 0;
        }
    }
    // A private region can contain GPU-only bytes that a CPU partial write must merge.
    // Remember only a complete directly imported range with no overlapping region.
    bool guest_authoritative = false;
    auto* direct = r.buffer_cache.GetDirectMemory();
    static const bool remember_fills = [] {
        const char* env = std::getenv("SHADGT_NATIVE_FILL_NEW_TARGETS");
        return !(env && env[0] == '0');
    }();
    if (remember_fills && pattern && direct && size && size <= 16_MB &&
        size <= ~u64{0} - address) {
        std::shared_lock lock{buffer_map_mutex};
        guest_authoritative = !RegionOver(address, size) && direct->EnsureImported(address, size);
    }
    {
        std::scoped_lock watch_lock{fill_watch_mutex};
        if (guest_authoritative) {
            // Retire any watches displaced by this bounded journal on the next cleanup.
            const auto old_ranges = registry->RecentFillRanges();
            for (const auto& [begin, end] : old_ranges) {
                retired_watch_ranges.emplace_back(VideoCore::PageManager::GetPageAddr(begin),
                    VideoCore::PageManager::GetNextPageAddr(end - 1));
            }
            WatchPages(address, size);
            fill_watched_ranges.emplace_back(VideoCore::PageManager::GetPageAddr(address),
                VideoCore::PageManager::GetNextPageAddr(address + size - 1));
        }
        registry->GpuWrote(address, size, pattern, exact, clock, frame, guest_authoritative);
    }
    // A fill of a stencil plane: depth images whose stencil is there clear it at next use.
    const auto it = stencil_owners.find(address);
    if (it == stencil_owners.end() || !pattern) {
        return;
    }
    const u32 lo = (*pattern)[0];
    const bool uniform = (*pattern)[0] == (*pattern)[1] && lo == (lo & 0xffu) * 0x01010101u;
    if (!uniform) {
        return;
    }
    for (auto* entry : it->second) {
        entry->stencil_clear_pending = true;
        entry->stencil_clear_value = static_cast<u8>(lo);
        entry->rewrite_clock = std::max(entry->rewrite_clock, clock);
    }
}

const Native::Rhi::Buffer* NativeRenderer::PatternBuffer(u32 lo, u32 hi, u64 bytes) {
    // NAT-134: a device buffer holding lo, hi, lo, hi... for fills, made once per pattern and
    // grown when a bigger picture needs it (only ever read afterwards).
    // FIX-GT7-123: every pattern kept its buffer, the size of the largest picture filled with it,
    // and a grown buffer's old one was never freed: in two races on 2026-11-08, 146 patterns held
    // 298 buffers, 1,487 MB of video memory (146 of 8 MB, 147 of 2 MB), never given back. The most
    // recently used patterns are kept, up to SHADGT_NATIVE_FILL_PATTERNS (64; 0: every pattern keeps
    // its buffer) and 256 MB; the others, and grown buffers' old ones (with 0 too), go once the
    // GPU ran the list that last could read them.
    static const u64 keep_count = [] {
        const char* env = std::getenv("SHADGT_NATIVE_FILL_PATTERNS");
        return env && *env ? u64{std::strtoull(env, nullptr, 10)} : u64{64};
    }();
    constexpr u64 KeepBytes = 256_MB;
    const u64 key = u64(lo) | (u64(hi) << 32);
    FillPattern& slot = fill_patterns[key];
    slot.used = ++pattern_clock;
    if (slot.buffer && slot.buffer->Size() >= bytes) {
        return slot.buffer.get();
    }
    // FIX-GT7-123: patterns let go lately, to count those made again soon after (more patterns in
    // use than are kept: each fill then makes its buffer again).
    static std::array<u64, 256> let_go{};
    static size_t let_go_count = 0; // entries written (the ring holds the last 256)
    static u64 made_again = 0;
    if (const auto known = let_go.begin() + std::min(let_go_count, let_go.size());
        !slot.buffer && std::find(let_go.begin(), known, key) != known) {
        ++made_again;
    }
    const u64 size = std::max<u64>(Common::AlignUp(bytes, 64_KB), 1_MB);
    auto buffer = device->CreateBuffer({.size = size,
                                        .usage = Native::Rhi::BufferUsageTransferDst |
                                                 Native::Rhi::BufferUsageTransferSrc,
                                        .memory = Native::Rhi::MemoryKind::DeviceLocal,
                                        .name = "native fill pattern"});
    if (!buffer) {
        if (!slot.buffer) {
            fill_patterns.erase(key); // FIX-GT7-123: no empty slot left behind
            return nullptr;
        }
        return slot.buffer.get();
    }
    Stream& s = Begin();
    EndRendering();
    const vk::Buffer handle{Handle<VkBuffer_T>(buffer->NativeHandle())};
    const auto transfer_barrier = [&] {
        const vk::MemoryBarrier2 barrier{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .dstAccessMask = vk::AccessFlagBits2::eTransferRead | vk::AccessFlagBits2::eTransferWrite,
        };
        s.cmd.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
    };
    if (lo == hi) {
        s.cmd.fillBuffer(handle, 0, VK_WHOLE_SIZE, lo);
    } else {
        // 8 KB of the pattern written in, then doubled by copies until the buffer is full.
        std::array<u32, 2048> words;
        for (size_t i = 0; i < words.size(); i += 2) {
            words[i] = lo;
            words[i + 1] = hi;
        }
        u64 filled = sizeof(words);
        s.cmd.updateBuffer(handle, 0, filled, words.data());
        while (filled < size) {
            transfer_barrier();
            const u64 chunk = std::min(filled, size - filled);
            s.cmd.copyBuffer(handle, handle, vk::BufferCopy{.srcOffset = 0, .dstOffset = filled,
                                                            .size = chunk});
            filled += chunk;
        }
    }
    transfer_barrier();
    ++s.commands;
    if (slot.buffer) {
        // Copies recorded before may still read it: freed once this list ran (FIX-GT7-123).
        pattern_bytes -= std::min(pattern_bytes, slot.buffer->Size());
        s.keep.push_back(std::move(slot.buffer));
    }
    pattern_bytes += buffer->Size();
    slot.buffer = std::move(buffer);
    // FIX-GT7-123: the least recently used other patterns go past the count or the bytes.
    static u64 dropped = 0;
    while (keep_count != 0 && (fill_patterns.size() > keep_count || pattern_bytes > KeepBytes)) {
        auto oldest = fill_patterns.end();
        for (auto it = fill_patterns.begin(); it != fill_patterns.end(); ++it) {
            if (it->first != key &&
                (oldest == fill_patterns.end() || it->second.used < oldest->second.used)) {
                oldest = it;
            }
        }
        if (oldest == fill_patterns.end()) {
            break;
        }
        if (oldest->second.buffer) {
            pattern_bytes -= std::min(pattern_bytes, oldest->second.buffer->Size());
            s.keep.push_back(std::move(oldest->second.buffer));
        }
        let_go[let_go_count++ % let_go.size()] = oldest->first;
        fill_patterns.erase(oldest);
        if (++dropped == 1 || dropped % 500 == 0) {
            LOG_WARNING(Render_Vulkan,
                        "FIX-GT7-123: {} fill patterns let go so far ({} kept, {:.0f} MB; {} made "
                        "again within 256 let go)",
                        dropped, fill_patterns.size(), pattern_bytes / 1048576.0, made_again);
        }
    }
    return slot.buffer.get();
}

bool NativeRenderer::FillImage(Native::ImageEntry& entry, u32 lo, u32 hi, u32 rows,
                               u32 first_layers, bool* out_of_memory) {
    // NAT-132/134: a picture filled with the pattern (two dwords, repeated), as memory holds it
    // after a fill: copied in from a buffer holding it (any format: every texel is the pattern's
    // bytes). `rows` != 0: only those rows of the first mip and layer (NAT-124), or of its first
    // layers with `first_layers` (FIX-GT7-031).
    const auto& info = entry.info;
    const u32 texel = info.props.is_depth
                          ? (info.pixel_format == vk::Format::eD16Unorm ||
                                     info.pixel_format == vk::Format::eD16UnormS8Uint
                                 ? 2u
                                 : 4u)
                          : info.num_bits / 8;
    if (texel == 0 || info.props.is_block || info.num_samples != 1 || !entry.image ||
        (lo != hi && texel < 8 && texel != 4)) {
        return false;
    }
    const auto& desc = entry.image->Desc();
    const u32 layers = desc.dim == Native::Rhi::ImageDim::D3 ? 1u : std::max(desc.layers, 1u);
    const u32 depth = desc.dim == Native::Rhi::ImageDim::D3 ? std::max(desc.depth, 1u) : 1u;
    const auto aspect = info.props.is_depth ? vk::ImageAspectFlagBits::eDepth
                                            : vk::ImageAspectFlagBits::eColor;
    boost::container::small_vector<vk::BufferImageCopy, 16> copies;
    u64 bytes = 0;
    if (desc.dim == Native::Rhi::ImageDim::D3 && entry.rewrite_bytes < info.guest_size) {
        // FIX-SGT-072: a guest prefix may end between slices, rows, or texels.
        // Pitched copies keep the lo/hi pattern in phase across padding.
        static const bool direct = [] {
            const char* env = std::getenv("SHADGT_NATIVE_VOLUME_FILL");
            return !(env && env[0] == '0');
        }();
        const auto& mip = info.mips_layout[0];
        const u32 pitch = mip.pitch ? mip.pitch : info.pitch;
        const u32 height = mip.height ? mip.height : info.size.height;
        const u64 written = entry.rewrite_bytes;
        if (!direct || info.props.is_tiled ||
            desc.width != info.size.width || desc.height != info.size.height ||
            desc.depth != info.size.depth ||
            mip.offset || (desc.mips > 1 && written > mip.size)) {
            return false;
        }
        const auto plan = Native::PlanLinearVolumeFill(desc.width, desc.height, desc.depth,
                                                       pitch, height, texel, written);
        if (!plan) return false;
        if (!plan->count) return true;
        for (const auto& region : std::span{plan->regions}.first(plan->count)) {
            if (info.props.is_depth && region.offset % 4) return false;
            copies.push_back(vk::BufferImageCopy{
                .bufferOffset = region.offset, .bufferRowLength = pitch, .bufferImageHeight = height,
                .imageSubresource{.aspectMask = aspect, .layerCount = 1},
                .imageOffset{0, static_cast<s32>(region.y), static_cast<s32>(region.z)},
                .imageExtent{region.width, region.height, region.depth},
            });
        }
        bytes = plan->buffer_bytes;
    } else {
        const u32 row_layers = rows ? std::clamp(first_layers, 1u, layers) : layers;
        const u32 height0 = rows ? std::min(rows, desc.height) : desc.height;
        const u32 mips = rows ? 1u : std::max(desc.mips, 1u);
        bytes = u64(desc.width) * height0 * texel * row_layers * depth;
        for (u32 m = 0; m < mips; ++m) {
            const u32 w = std::max(desc.width >> m, 1u);
            const u32 h = std::max(height0 >> m, 1u);
            copies.push_back(vk::BufferImageCopy{
                .bufferRowLength = w, .bufferImageHeight = h,
                .imageSubresource{.aspectMask = aspect, .mipLevel = m, .layerCount = row_layers},
                .imageExtent{w, h, std::max(depth >> m, 1u)},
            });
        }
    }
    if (info.props.is_bgr_packed_float) {
        lo = VideoCore::PackedFloatToVulkan(lo);
        hi = VideoCore::PackedFloatToVulkan(hi);
    }
    // FIX-GT7-187: a failed grow can return the old buffer. Check the end of the last copy.
    const Native::Rhi::Buffer* pattern = PatternBuffer(lo, hi, bytes);
    if (!pattern || pattern->Size() < bytes) {
        if (out_of_memory) *out_of_memory = true;
        return false;
    }
    Stream& s = Begin();
    GlobalBarrier(); // the work before is done with the picture
    const vk::Buffer buffer{Handle<VkBuffer_T>(pattern->NativeHandle())};
    GpuNote(s, [&](std::string& note) { // DIAG-GT7-749
        note += fmt::format(" fill {:x} {}x{}x{} {:x},{:x}", info.guest_address, info.size.width, info.size.height, layers, lo, hi);
    });
    s.cmd.copyBufferToImage(buffer, vk::Image{Handle<VkImage_T>(entry.image->NativeHandle())},
                            vk::ImageLayout::eGeneral,
                            vk::ArrayProxy<const vk::BufferImageCopy>(
                                static_cast<u32>(copies.size()), copies.data()));
    Written(&entry, entry.rewrite_clock); // NAT-148
    s.buffers_written = true; // the next work waits for the fill
    ++s.commands;
    return true;
}

bool NativeRenderer::NextCopyCovers(Native::ImageEntry& entry) {
    // PERF-GT7-703: GT7 fills the memory of its small bloom pictures with zeros in every frame, and the texture over
    // each is then made of the target just drawn there: the clear was overwritten by the very next copy.
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_GT7_DEAD_CLEARS");
        return Common::IsGt7() && !(env && env[0] == '0');
    }();
    const auto& info = entry.info;
    if (!on || WholeSourcesOn() || !entry.image || !entry.sources_dirty.load(std::memory_order_relaxed) ||
        info.props.is_depth || info.props.is_block || info.num_samples != 1 ||
        (entry.possible_depth_twin.load(std::memory_order_acquire) &&
         LiverpoolToVK::IsFormatDepthCompatible(info.pixel_format))) {
        return false;
    }
    const auto& desc = entry.image->Desc();
    if (desc.dim != Native::Rhi::ImageDim::D2 || desc.mips > 1 || desc.layers > 1 ||
        desc.width != info.size.width || desc.height != info.size.height) {
        return false;
    }
    static thread_local std::vector<Native::SourceLink> links;
    {
        std::scoped_lock lock{entry.sources_mutex};
        links.assign(entry.sources.begin(), entry.sources.end());
    }
    // The one RefreshSources will copy: the newest, the first of equals.
    const Native::SourceLink* newest = nullptr;
    u64 newest_version = 0;
    for (const auto& link : links) {
        auto& source = *link.source;
        if (&source == &entry || !source.image || source.reused.load(std::memory_order_relaxed) ||
            source.write_version.load(std::memory_order_relaxed) == 0) {
            continue;
        }
        const u64 version = SubVersion(source, u32(link.place.src_mip), u32(link.place.src_layer));
        if (version > newest_version) {
            newest = &link;
            newest_version = version;
        }
    }
    if (!newest) {
        return false;
    }
    const u64 foreign = entry.from_cpu ? entry.foreign_clock.load(std::memory_order_relaxed) : u64{0};
    const u64 holds = std::max({entry.write_version.load(std::memory_order_relaxed), entry.rewrite_clock, foreign,
                                held_versions[&entry][0]});
    const auto& place = newest->place;
    const auto& size = newest->source->info.size;
    return newest_version > holds && place.mip == 0 && place.layer == 0 && !place.blocks &&
           place.width >= info.size.width && place.height >= info.size.height &&
           (size.width >> place.src_mip) >= info.size.width && (size.height >> place.src_mip) >= info.size.height;
}

void NativeRenderer::RefreshCleared(Native::ImageEntry& entry, bool skipped) {
    RefreshSources(entry);
    if (!skipped || held_versions[&entry][0] > entry.rewrite_clock) {
        return;
    }
    // Another thread took the source away in between, so nothing was copied: the clear after all.
    Stream& s = Begin();
    GlobalBarrier();
    s.cmd.clearColorImage(vk::Image{Handle<VkImage_T>(entry.image->NativeHandle())}, vk::ImageLayout::eGeneral,
                          vk::ClearColorValue{},
                          vk::ImageSubresourceRange{.aspectMask = vk::ImageAspectFlagBits::eColor,
                                                    .levelCount = VK_REMAINING_MIP_LEVELS,
                                                    .layerCount = VK_REMAINING_ARRAY_LAYERS});
    s.buffers_written = true;
    ++s.commands;
    static std::atomic<u32> count{0};
    if (const u32 n = ++count; std::has_single_bit(n)) {
        LOG_WARNING(Render_Vulkan, "PERF-GT7-703: a left-out clear was made after all, {} so far", n);
    }
}

bool NativeRenderer::ApplyRewrite(Native::ImageEntry& entry, bool copied_next) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::ApplyRewrite}; // DIAG-SGT-023
    registry->QueueUploadForUse(entry);
    using Rewrite = Native::ImageEntry::Rewrite;
    if (entry.rewrite == Rewrite::None && !entry.stencil_clear_pending) {
        return false;
    }
    // FIX-SGT-072 (review): after an attempt that failed for lack of memory in this frame, a
    // partial 3D fill waits for a later one (a failed allocation can take milliseconds).
    if (entry.volume_fill_failed_frame == frame && entry.rewrite == Rewrite::Clear &&
        !entry.stencil_clear_pending && entry.rewrite_bytes < entry.info.guest_size &&
        entry.image && entry.image->Desc().dim == Native::Rhi::ImageDim::D3) {
        return false;
    }
    auto claim = registry->ClaimRememberedFill(entry);
    bool fill_pending = false; // FIX-SGT-072 (review): the fill is tried again at the next use
    const auto retire_claim = [&] {
        if (fill_pending) {
            registry->ReturnRememberedFill(entry, claim); // its receipt waits for that attempt
            return;
        }
        // Attach after recording: PatternBuffer/GlobalBarrier can splice while
        // preparing the clear, so an earlier stream is not its completion tick.
        if (claim.receipt) Begin().remembered_fill_receipts.push_back(std::move(claim.receipt));
    };
    if (!claim.valid) {
        entry.rewrite = Rewrite::Upload;
    }
    const auto& info = entry.info;
#if !defined(NDEBUG)
    if (Native::WatchedTexture(info.guest_address, info.guest_address + 1) &&
        Native::WatchSample()) {
        LOG_WARNING(Render_Vulkan, "FIX-153 watch: apply {} to {} {:#x} ({:#x} bytes of {:#x}, "
                    "pattern {:#x} {:#x})",
                    entry.rewrite == Rewrite::Clear    ? "clear"
                    : entry.rewrite == Rewrite::Upload ? "upload"
                                                       : "stencil clear",
                    entry.from_cpu ? "texture" : "target", info.guest_address, entry.rewrite_bytes,
                    info.guest_size, entry.rewrite_pattern[0], entry.rewrite_pattern[1]);
    }
#endif
    if (SeqTraced(&entry)) {
        LOG_WARNING(Render_Vulkan, "DIAG-208: frame {} rewrite {} {:#x} ({:#x} bytes of {:#x}, "
                    "pattern {:#x} {:#x}, clock {}) @{}", frame,
                    entry.rewrite == Rewrite::Clear    ? "clear"
                    : entry.rewrite == Rewrite::Upload ? "upload"
                                                       : "stencil clear",
                    info.guest_address, entry.rewrite_bytes, info.guest_size,
                    entry.rewrite_pattern[0], entry.rewrite_pattern[1], entry.rewrite_clock,
                    static_cast<const void*>(&entry)); // DIAG-208 (diagnosis)
    }
    const Rewrite rewrite = std::exchange(entry.rewrite, Rewrite::None);
    const bool stencil = std::exchange(entry.stencil_clear_pending, false) &&
                         info.props.has_stencil && entry.image;
    const u32 lo = entry.rewrite_pattern[0];
    const u32 hi = entry.rewrite_pattern[1];
    const bool partial = rewrite == Rewrite::Clear && entry.rewrite_bytes < info.guest_size;
    // What a clear command can do: a depth plane filled with one value (32-bit float, or 16-bit
    // unorm), a color picture filled with zeros.
    std::optional<float> depth_value;
    bool color_zero = false;
    if (rewrite == Rewrite::Clear && !partial) {
        if (info.props.is_depth) {
            const auto format = info.pixel_format;
            const bool d16 = format == vk::Format::eD16Unorm || format == vk::Format::eD16UnormS8Uint;
            if (!d16 && lo == hi) {
                depth_value = std::bit_cast<float>(lo);
            } else if (d16 && lo == hi && (lo >> 16) == (lo & 0xffffu)) {
                depth_value = float(lo & 0xffffu) / 65535.0f;
            }
        } else if (!info.props.is_block && lo == 0 && hi == 0) {
            color_zero = true;
        }
    }
    if (partial && entry.image && entry.image->Desc().dim == Native::Rhi::ImageDim::D3) {
        // FIX-SGT-072 (review): only a fill that failed for lack of memory is tried again, at
        // the picture's next use in a later frame, VolumeFillAttempts times in a row; any other
        // failure drops it, as before.
        constexpr u8 VolumeFillAttempts = 3;
        bool out_of_memory = false;
        bool filled = FillImage(entry, lo, hi, 0, 1, &out_of_memory);
        if (!filled && !out_of_memory && info.num_samples == 1) {
            // Checked and allocated before the barrier: a rejected attempt splits no pass.
            using PartialFill = Native::ImageRegistry::PartialFill;
            const u64 written = entry.rewrite_bytes;
            const auto ready = registry->PreparePartialVolumeFill(entry, written);
            const auto* pattern = ready == PartialFill::Ready ? PatternBuffer(lo, hi, written)
                                                              : nullptr;
            if (pattern && pattern->Size() >= written) {
                Stream& s = Begin();
                GlobalBarrier();
                filled = registry->RecordPartialVolumeFill(*s.list, entry, *pattern, written);
                if (filled) {
                    s.pipelines.Invalidate(); // the tiler binds its own pipeline and descriptors
                    ForgetBindings(s);
                    Written(&entry, entry.rewrite_clock);
                    s.buffers_written = true;
                    ++s.commands;
                }
            } else {
                out_of_memory = ready != PartialFill::Ineligible;
            }
        }
        if (filled || !out_of_memory) {
            entry.volume_fill_failures = 0;
        } else {
            entry.volume_fill_failed_frame = frame;
            fill_pending = ++entry.volume_fill_failures < VolumeFillAttempts;
            if (fill_pending) {
                entry.rewrite = Rewrite::Clear;
            } else {
                entry.volume_fill_failures = 0; // dropped, as before
            }
        }
        if (filled) NATIVE_DIAGNOSTIC(++stats.rewrite_partial);
    } else if (partial) {
        // NAT-124: a fill of the first bytes only: those rows of the first mip and layer.
        const u32 texel = info.props.is_depth ? 4u : std::max(info.num_bits / 8, 1u);
        const u64 row_bytes = u64(std::max(info.pitch, info.size.width)) * texel;
        const u32 rows = u32(std::min<u64>((entry.rewrite_bytes + row_bytes - 1) / row_bytes,
                                           info.size.height));
        const auto* image = entry.image.get();
        const u32 image_texel = info.props.is_depth
            ? ((info.pixel_format == vk::Format::eD16Unorm ||
                info.pixel_format == vk::Format::eD16UnormS8Uint) ? 2u : 4u)
            : info.num_bits / 8;
        const u64 layer_stride = info.resources.layers ? info.guest_size / info.resources.layers : 0;
        const auto whole_layers = image && image->Desc().width == info.size.width &&
                                  image->Desc().height == info.size.height &&
                                  image->Desc().height != 0 && image->Desc().depth == 1
          ? Native::WholeLayerClearCount(
            info.guest_size, entry.rewrite_bytes, info.resources.layers, image->Desc().layers,
            info.resources.levels, image->Desc().mips, info.mips_layout[0].offset,
            info.mips_layout[0].size, image->Desc().dim == Native::Rhi::ImageDim::D2,
            info.props.is_volume, Native::WholeLayerPatternSafe(lo, hi, image_texel, layer_stride)) : 0;
        const bool filled_layers = whole_layers && FillImage(entry, lo, hi, image->Desc().height,
                                                              whole_layers);
        if (filled_layers || (rows != 0 && FillImage(entry, lo, hi, rows))) {
            NATIVE_DIAGNOSTIC(++stats.rewrite_partial);
        }
    } else if (rewrite == Rewrite::Clear && !depth_value && !color_zero) {
        // NAT-132: other patterns (GT Sport fills pictures in its scratch pool with non-zero
        // values) are filled in on the GPU; uploading them from memory cost 1-3 GB a second in
        // the menus.
        if (FillImage(entry, lo, hi, 0)) {
            NATIVE_DIAGNOSTIC(++stats.rewrite_fills);
        } else if (info.num_samples == 1) {
            registry->RequestUpload(entry); // in GPU order, before the next draw or dispatch
            NATIVE_DIAGNOSTIC(++stats.rewrite_uploads);
        }
    } else if (rewrite == Rewrite::Upload && info.num_samples == 1) {
        registry->RequestUpload(entry);
        NATIVE_DIAGNOSTIC(++stats.rewrite_uploads);
    }
    if (!depth_value && !color_zero && !stencil) {
        retire_claim();
        return false;
    }
    if (copied_next && color_zero && !stencil && NextCopyCovers(entry)) { // PERF-GT7-703
        Written(&entry, entry.rewrite_clock);
        retire_claim();
        return true;
    }
    Stream& s = Begin();
    BarrierForFill(s, &entry, {}); // the work before is done with the picture
    GpuNote(s, [&](std::string& note) { // DIAG-GT7-749
        note += fmt::format(" clear {:x} {}x{} m{} l{} {}", info.guest_address, info.size.width, info.size.height, info.resources.levels,
                            info.resources.layers, vk::to_string(info.pixel_format));
    });
    const vk::Image image{Handle<VkImage_T>(entry.image->NativeHandle())};
    const auto range = [](vk::ImageAspectFlags aspect) {
        return vk::ImageSubresourceRange{
            .aspectMask = aspect,
            .baseMipLevel = 0,
            .levelCount = VK_REMAINING_MIP_LEVELS,
            .baseArrayLayer = 0,
            .layerCount = VK_REMAINING_ARRAY_LAYERS,
        };
    };
    if (depth_value) {
        s.cmd.clearDepthStencilImage(image, vk::ImageLayout::eGeneral,
                                     vk::ClearDepthStencilValue{.depth = *depth_value},
                                     range(vk::ImageAspectFlagBits::eDepth));
    }
    if (stencil) {
        s.cmd.clearDepthStencilImage(
            image, vk::ImageLayout::eGeneral,
            vk::ClearDepthStencilValue{.stencil = entry.stencil_clear_value},
            range(vk::ImageAspectFlagBits::eStencil));
    }
    if (color_zero) {
        s.cmd.clearColorImage(image, vk::ImageLayout::eGeneral, vk::ClearColorValue{},
                              range(vk::ImageAspectFlagBits::eColor));
    }
    FillRecorded(s);
    Written(&entry, entry.rewrite_clock); // NAT-148
    s.buffers_written = true; // the next work waits for the clear
    ++s.commands;
    NATIVE_DIAGNOSTIC(++stats.rewrite_clears);
    retire_claim();
    return false;
}

void NativeRenderer::ReadFillShader(const Shader::Info& cs, DrawBindings& b) {
    // GT Sport's fill shader reads [lo, hi, count] from its first buffer and writes lo, hi,
    // lo, hi... (count dwords) to its second: a memset of depth buffers, stencil planes and
    // pictures.
    constexpr u64 FillShader = 0x8aa6e00c;
    // FIX-GT7-031: GT7's is the same shader. Without it, its fills of targets were lost: the
    // headlight shadow maps were never cleared and kept the nearest depth of every frame since
    // the race began, so the lights lit only what no object ever covered (the middle of the road).
    // SHADGT_NATIVE_GT7_FILLS=0: as before.
    // FIX-GT7-324: only the low half of its hash is compared. The high half is shared by a game
    // version's library shaders and changed from 1.71 (0xabe48410) to 1.73 (0x34c21991), so on
    // 1.73 every fill was missed again: the low-resolution effect layer, which shares its memory
    // with other passes, was drawn into without being cleared.
    constexpr u32 FillShaderGt7Low = 0x8a360b66;
    static const bool gt7_fills = [] {
        const char* env = std::getenv("SHADGT_NATIVE_GT7_FILLS");
        return !(env && env[0] == '0');
    }();
    if ((cs.pgm_hash != FillShader && !(gt7_fills && u32(cs.pgm_hash) == FillShaderGt7Low)) ||
        cs.buffers.size() < 2) {
        return;
    }
    const Shader::BufferResource* args = nullptr;
    const Shader::BufferResource* out = nullptr;
    for (const auto& desc : cs.buffers) {
        if (desc.IsSpecial()) {
            continue;
        }
        if (desc.is_written) {
            out = out ? out : &desc;
        } else {
            args = args ? args : &desc;
        }
    }
    if (!args || !out) {
        return;
    }
    const auto args_sharp = args->GetSharp(cs);
    const auto out_sharp = out->GetSharp(cs);
    const void* arguments = reinterpret_cast<const void*>(args_sharp.base_address);
    if (args_sharp.base_address == 0 || !Native::Readable(arguments, 12)) {
        return;
    }
    std::array<u32, 3> words{};
    if (b.fill_arguments_snapshot) {
        words = *b.fill_arguments_snapshot;
    } else {
        std::memcpy(words.data(), arguments, sizeof(words));
    }
    b.fill_pattern = std::array<u32, 2>{words[0], words[1]};
    b.fill_address = out_sharp.base_address;
    b.fill_size = std::min<u64>(u64(words[2]) * 4, out_sharp.GetSize());
    NATIVE_DIAGNOSTIC(++stats.fill_shaders);
}

bool NativeRenderer::MetaClearDispatch(const Shader::Info& cs) {
    // As IsComputeMetaClear: a shader writing a known CMASK/HTILE without tile address math
    // (no XOR) and reading none clears it. The dispatch still runs (FIX-112: GT Sport reuses
    // such memory for pictures).
    for (const auto& desc : cs.buffers) {
        if (!desc.IsSpecial() && !desc.is_written &&
            known_meta.contains(desc.GetSharp(cs).base_address)) {
            return false;
        }
    }
    if (cs.has_bitwise_xor) {
        return false;
    }
    bool cleared = false;
    for (const auto& desc : cs.buffers) {
        const VAddr address = desc.GetSharp(cs).base_address;
        if (!desc.IsSpecial() && desc.is_written && known_meta.contains(address)) {
            cleared_meta.insert(address);
            ++image_epoch; // FEAT-SGT-089
            cleared = true;
            if (r.FrameDumpActive()) {
                r.FrameDumpEvent(fmt::format("dispatch: metadata clear {:#x}", address));
            }
        }
    }
    NATIVE_DIAGNOSTIC(stats.meta_clears += cleared);
    return cleared;
}

/// FIX-GT7-785: GT7 counts on the GPU what it sees of each mesh: cs 0x5972569e adds to a table of {count, place}, once or more a
/// round, 0x9c199f98 sums it up. Neither clears the table: the game's CPU stores zeros there. Where guest memory still held 0
/// (what the GPU counted there before never went back to it) such a store changes nothing, and a refreshed region keeps the
/// GPU's words the CPU did not change (FIX-GT7-458, FIX-173): the old counts stayed and the new ones went on top, some ten
/// tables a frame. Draws then had more instances than were seen, and some a first instance past the end of the list (13,087
/// of 765): zeros for a matrix, the wrong surfaces of single pictures. The table is cleared here when a round starts.
/// SHADGT_GT7_CLEAR_COUNTERS=0: as before.
void NativeRenderer::ClearCullCounters(const Shader::Info& stage, u64 program, Stream& s) {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_GT7_CLEAR_COUNTERS");
        return !(env && env[0] == '0');
    }();
    std::optional<AmdGpu::Buffer> table; // the last one it writes: the culling's first is its answer for each instance
    for (const auto& desc : stage.buffers) {
        if (desc.IsSpecial() || !desc.is_written) continue;
        const auto sharp = desc.GetSharp(stage);
        if (sharp.GetStride() == 8 && sharp.base_address && sharp.GetSize()) table = sharp;
    }
    if (!table) return;
    const VAddr base = table->base_address;
    static std::vector<VAddr> open; // tables counted into and not summed up yet; the recorder's
    const auto known = std::ranges::find(open, base);
    if (program == 0x9c199f98) {
#ifdef RYGT_VR_DEV
        if (known == open.end()) {
            static u32 told = 0;
            if (told++ < 20) std::fprintf(stderr, "[counters] summed up, not counted: %llx, frame %llu\n", (unsigned long long)base, (unsigned long long)frame);
        }
#endif
        if (known != open.end()) open.erase(known);
        return;
    }
    if (known != open.end()) return;
    if (open.size() >= 256) open.erase(open.begin());
    open.push_back(base);
    const u64 size = table->GetSize();
    const Region* const region = RegionOver(base, size);
    const bool inside = region && base >= region->begin && base + size <= region->end && (base & 3) == 0 && (size & 3) == 0;
#ifdef RYGT_VR_DEV
    { // DIAG-GT7-785: is it the CPU that clears them?
        static u64 rounds = 0, outside = 0, not_zero = 0, large = 0, next = 0;
        static std::vector<u32> words;
        words.resize(std::min<u64>(size, 1_MB) / 4);
        ++rounds, outside += !inside, large += size > 64_KB;
        if (Core::RytyMemory::GuardedCopy(words.data(), reinterpret_cast<const void*>(base), words.size() * 4)) {
            const auto first = std::ranges::find_if(words, [](u32 w) { return w != 0; });
            if (first != words.end() && not_zero++ < 20)
                std::fprintf(stderr, "[counters] guest memory not 0 at the start of a round: %llx+%llx, word %zu is %x, frame %llu%s\n", (unsigned long long)base, (unsigned long long)size, size_t(first - words.begin()), *first, (unsigned long long)frame, in_async ? ", compute queue" : "");
        }
        if (frame >= next) {
            next = frame + 900;
            std::fprintf(stderr, "[counters] %llu rounds, %llu outside a region, %llu over 64 KB, guest memory not 0 in %llu\n", (unsigned long long)rounds, (unsigned long long)outside, (unsigned long long)large, (unsigned long long)not_zero);
        }
    }
#endif
    if (!on || !inside) return; // read in guest memory: the game's zeros are there
    const vk::MemoryBarrier2 before{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                                    .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                                    .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                                    .dstAccessMask = vk::AccessFlagBits2::eTransferWrite};
    const vk::MemoryBarrier2 after{.srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                                   .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                                   .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                                   .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite};
    s.cmd.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &before});
    s.cmd.fillBuffer(vk::Buffer{Handle<VkBuffer_T>(region->buffer->NativeHandle())}, base - region->begin, size, 0);
    s.cmd.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &after});
}

#ifdef RYGT_VR_DEV
/// PERF-GT7-867 (RYGT_TEST_CUBE_CHECK=1): every 37th job that wrote into a cube runs a second time the old way, into its small
/// pictures, set to zero before; both results are read back and compared. The same: right levels and faces, all texels written.
void NativeRenderer::CheckCubeJob(const ComputePipeline& pipeline, const AmdGpu::Regs& regs, std::span<const CubePart> parts,
                                  u32 x, u32 y, u32 z) {
    struct Level {
        u32 mip, layer, width, height;
        u64 offset;
    };
    struct Check {
        std::unique_ptr<Native::Rhi::Buffer> texels; ///< all levels of the cube's, then all of the small pictures'
        u64 half = 0, tick = 0, frame = 0, program = 0;
        VAddr cube = 0;
        std::vector<Level> levels;
    };
    static std::vector<Check> waiting; // the recorder's
    static u64 jobs = 0, same = 0, wrong = 0, blank = 0;
    const u64 done = r.scheduler.GetWorkSemaphore()->KnownGpuTick();
    std::erase_if(waiting, [&](const Check& check) {
        if (check.tick > done) return false;
        check.texels->Invalidate(0, check.half * 2);
        const u8* const bytes = check.texels->Mapped();
        for (const Level& level : check.levels) {
            const u64 count = u64(level.width) * level.height;
            u64 differ = 0, first = 0, lit = 0;
            u32 got = 0, wanted = 0;
            for (u64 i = 0; i < count; ++i) {
                u32 a, c;
                std::memcpy(&a, bytes + level.offset + i * 4, 4);
                std::memcpy(&c, bytes + check.half + level.offset + i * 4, 4);
                lit += c != 0;
                if (a != c && differ++ == 0) first = i, got = a, wanted = c;
            }
            blank += lit == 0;
            ++(differ ? wrong : same);
            if (differ && wrong <= 100) {
                std::fprintf(stderr, "[cube] DIFFERS: frame %llu, job %llx, cube %llx level %u face %u: %llu of %llu texels, first %llu,%llu %08x, "
                             "the old way %08x\n", (unsigned long long)check.frame, (unsigned long long)check.program, (unsigned long long)check.cube,
                             level.mip, level.layer, (unsigned long long)differ, (unsigned long long)count, (unsigned long long)(first % level.width),
                             (unsigned long long)(first / level.width), got, wanted);
            }
        }
        if (static u64 told = 0; same + wrong >= told + 200) {
            told = same + wrong;
            std::fprintf(stderr, "[cube] check: %llu levels the same (%llu of all compared were black), %llu differ\n", (unsigned long long)same,
                         (unsigned long long)blank, (unsigned long long)wrong);
        }
        return true;
    });
    if (jobs++ % 37 != 0 || waiting.size() >= 16) return;
    Check check{.frame = frame, .program = pipeline.GetStage(Shader::SwStage::Compute).pgm_hash};
    std::vector<vk::BufferImageCopy> from_cube, from_small;
    const Native::ImageEntry* cube = nullptr;
    for (const CubePart& part : parts) {
        if (part.stored < 0) continue;
        if (cube && cube != part.entry) return;
        cube = part.entry;
        const u32 mip = part.range.mip, layer = part.range.layer;
        const u32 width = std::max(cube->info.size.width >> mip, 1u), height = std::max(cube->info.size.height >> mip, 1u);
        check.levels.push_back({mip, layer, width, height, check.half});
        vk::BufferImageCopy copy{
            .bufferOffset = check.half,
            .imageSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor, .mipLevel = mip, .baseArrayLayer = layer, .layerCount = 1},
            .imageOffset = {0, 0, 0},
            .imageExtent = {width, height, 1},
        };
        from_cube.push_back(copy);
        copy.imageSubresource.mipLevel = copy.imageSubresource.baseArrayLayer = 0;
        from_small.push_back(copy);
        check.half += u64(width) * height * 4;
    }
    if (!cube) return;
    check.cube = cube->info.guest_address;
    check.texels = device->CreateBuffer({.size = check.half * 2,
                                         .usage = Native::Rhi::BufferUsageTransferDst | Native::Rhi::BufferUsageStorage,
                                         .memory = Native::Rhi::MemoryKind::Readback,
                                         .name = "cube check"});
    if (!check.texels || !check.texels->Mapped()) return;
    const vk::Buffer buffer{Handle<VkBuffer_T>(check.texels->NativeHandle())};
    Stream& s = Begin();
    GlobalBarrier();
    s.cmd.copyImageToBuffer(vk::Image{Handle<VkImage_T>(cube->image->NativeHandle())}, vk::ImageLayout::eGeneral, buffer, from_cube);
    ++s.commands;
    // The small pictures' versions stay older than the cube's: whatever reads them later copies the cube's level first.
    DrawBindings& b = NextBindings();
    b.Clear();
    b.push = UserData(regs);
    cube_plain = true;
    BindStagesStable(pipeline.GetStages(), regs, true, b);
    cube_plain = false;
    check.tick = r.scheduler.CurrentTick() + 1;
    if (b.failed || b.stored.size() != from_small.size() || std::ranges::any_of(b.stored, [](const auto* e) { return !e; })) {
        check.levels.clear(); // (kept for the copy recorded above)
        waiting.push_back(std::move(check));
        return;
    }
    PrepareImages();
    GlobalBarrier();
    for (const auto* small : b.stored) {
        s.cmd.clearColorImage(vk::Image{Handle<VkImage_T>(small->image->NativeHandle())}, vk::ImageLayout::eGeneral, vk::ClearColorValue{},
                              vk::ImageSubresourceRange{.aspectMask = vk::ImageAspectFlagBits::eColor, .levelCount = 1, .layerCount = 1});
    }
    GlobalBarrier();
    const CmdBuf cmdbuf{s.cmd};
    s.pipelines.Compute(pipeline.Handle(), r.instance.IsIntel(), [&] {
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline.Handle());
    });
    PushBindings(pipeline, vk::PipelineBindPoint::eCompute, b);
    if (!b.failed) cmdbuf.dispatch(x, y, z);
    s.buffers_written = true;
    ++s.commands;
    GlobalBarrier();
    for (size_t i = 0; i < from_small.size(); ++i) {
        from_small[i].bufferOffset += check.half;
        s.cmd.copyImageToBuffer(vk::Image{Handle<VkImage_T>(b.stored[i]->image->NativeHandle())}, vk::ImageLayout::eGeneral, buffer, from_small[i]);
    }
    GlobalBarrier();
    ++s.commands;
    check.tick = r.scheduler.CurrentTick() + 1;
    waiting.push_back(std::move(check));
}
#endif

void NativeRenderer::DispatchDirect() {
    const RytyVr::Early::DispatchScope dispatching; // PERF-GT7-769
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::DispatchTotal}; // DIAG-SGT-023
    GpuMarkers::ResetInputs(); // DIAG-SGT-474
    YieldToMappingChanges(); // PERF-GTS-368
    std::scoped_lock lock{mutex};
    LeanTimer lean_timer{&Native::DrawTicks::dispatches, Native::MemoLeanDispatchTicks}; // PERF-SGT-472
    Native::MemoCount(Native::MemoLeanDispatches);
    AmdGpu::RecorderParts::Scope recorder_part{AmdGpu::RecorderParts::Part::Dispatches};
#if !defined(NDEBUG)
    const auto start = std::chrono::steady_clock::now();
    struct Timed {
        std::chrono::steady_clock::time_point start;
        u64& total;
        ~Timed() {
            total += std::chrono::duration_cast<std::chrono::nanoseconds>(
                         std::chrono::steady_clock::now() - start)
                         .count();
        }
    } timed{start, stats.dispatch_ns};

#endif
#if !defined(NDEBUG)
    SceneTrace::CpuScope scene_trace{r.FrameDumpCollecting(),frame,"dispatch"};
#endif
    if(SceneTrace::Id())r.FrameDumpEvent(fmt::format("scene-pass id={} kind=dispatch",SceneTrace::Id()));
#if !defined(NDEBUG)
    t_timed = false; // OPT-001: the phase timers are the draws'
#endif
    r.scheduler.PopPendingOperations();
    const auto& cs_program = r.liverpool->DrawCsRegs();
    const ComputePipeline* pipeline = r.AcquireComputePipeline();
    if (!pipeline) {
        NATIVE_DIAGNOSTIC(++stats.no_pipeline);
        RytyVr::Events::Note("dispatch left out", g_bind_hash); // DIAG-GT7-777
#if !defined(NDEBUG) || defined(SHADGT_DIAGNOSTICS)
        if (r.FrameDumpActive() && r.FrameDumpCollecting()) { // DIAG-SGT-313
            r.FrameDumpEvent(fmt::format("skipped dispatch (no pipeline): cs {:#x}",
                                         cs_program.Address<u32*>()
                                             ? AmdGpu::GetParams(cs_program).hash
                                             : 0));
        }
#endif
        return;
    }
#ifndef NDEBUG
    if (GeometryTrace::current)
        GeometryTrace::Record("dispatch_pipeline", GeometryTrace::current,
            pipeline->GetStage(Shader::SwStage::Compute).pgm_hash,
            reinterpret_cast<std::uintptr_t>(pipeline), 0);
#endif
    const auto& regs = r.liverpool->DrawRegs();
#ifdef RYGT_VR_DEV
    if (RytyVr::Ab::QueueHidden(AmdGpu::t_guest_queue)) return; // DIAG-GT7-847
    if (RytyVr::Ab::CubeHidden(AmdGpu::t_guest_queue, pipeline->GetStage(Shader::SwStage::Compute).pgm_hash)) return; // DIAG-GT7-868
    if (RytyVr::LeaveProgramOut('c', pipeline->GetStage(Shader::SwStage::Compute).pgm_hash, frame)) return; // DIAG-GT7-348
#endif
#ifdef RYGT_VR_DEV
    AmdGpu::g_job_kind = 3, AmdGpu::g_job_width = AmdGpu::g_job_height = 0;
#endif
#ifdef RYGT_VR_DEV
    { // DIAG-GT7-835: [jobs] tells the programs apart, as the two halves of the hash
        const u32 hash = u32(pipeline->GetStage(Shader::SwStage::Compute).pgm_hash);
        AmdGpu::g_job_width = hash >> 16, AmdGpu::g_job_height = hash & 0xffff;
    }
#endif
    const bool may_repeat = RepeatedJobs() != 0 && RytyVr::Ab::Side('j') && RepeatsJobs(pipeline->GetStage(Shader::SwStage::Compute).pgm_hash);
    if (may_repeat && RepeatJob(*pipeline, cs_program.dim_x, cs_program.dim_y, cs_program.dim_z)) { // PERF-GT7-835
        Report();
        return;
    }
    const bool cleared_meta_now = MetaClearDispatch(pipeline->GetStage(Shader::SwStage::Compute));
    const AsyncScope async_scope{*this, &pipeline->GetStage(Shader::SwStage::Compute)}; // FEAT-GT7-300
    SideJob side{*this, *pipeline}; // PERF-SGT-496
    if (r.FrameDumpActive()) {
        r.FrameDumpDispatch(pipeline->GetStage(Shader::SwStage::Compute), cs_program,
                            false); // NAT-118
    }
    UiHires::Get().scale = 0.f;
    SyncUiReads(pipeline->GetStages());
    Stream& s = Begin();
    const u64 work_before = s.resource_recording_serial;
    std::optional<RepeatedJob::Stamps> stamps; // PERF-GT7-835: from before its first look-up
    if (may_repeat && in_async && !cleared_meta_now) stamps = JobStamps(s);
    const u32 rows_before = direct_rows;
    direct_row_bits = 0;
    DrawBindings& b = NextBindings();
    std::optional<Native::OrderedTiming::Scope> bind_phase; // DIAG-SGT-023
    bind_phase.emplace(Native::OrderedTiming::BindPhase);
    b.Clear();
    lent_counters.lent = false;
    b.push = UserData(regs);
    // PERF-GT7-734: the depth map is not copied into a picture of which only a tile is written.
    const u64 bound_program = pipeline->GetStage(Shader::SwStage::Compute).pgm_hash;
    const int tile_mode = bound_program == ShadowTileProgram ? ShadowTileMode() : 0;
    struct TileScope {
        bool& on;
        ~TileScope() {
            on = false;
        }
    } tile_scope{tile_dispatch};
    tile_dispatch = tile_mode == 1 && !in_async && RytyVr::SceneRuns() && cs_program.dim_z == 1 && cs_program.start_x == 0 &&
                    cs_program.start_y == 0 && cs_program.start_z == 0 && cs_program.num_thread_x.full == 8 &&
                    cs_program.num_thread_y.full == 8 && cs_program.num_thread_z.full == 1;
    std::optional<vk::Rect2D> shadow_tile;
    static const bool cull_writeback_once = [] { // PERF-GT7-833
        const char* env = std::getenv("SHADGT_GT7_CULL_WRITEBACK");
        return !(env && env[0] == '0');
    }();
    TileScope round_scope{hold_round}; // off again at the end
    // PERF-GT7-861: 0x7dd8d7b6, which makes the lists, too. In some sessions (one start of a hundred at SUGO) its table shares pages
    // with what the CPU writes: 8,000 jobs a second had a plan of 150 parts each, none could be repeated, half the pictures.
    static const bool lists_too = [] {
        const char* env = std::getenv("SHADGT_GT7_LIST_WRITEBACK");
        return !(env && env[0] == '0');
    }();
    hold_round = cull_writeback_once && in_async &&
                 (bound_program == 0x5972569e || (lists_too && bound_program == 0x7dd8d7b6 && RytyVr::Ab::Side('h')));
#ifdef RYGT_VR_DEV
    static const bool test_lists = std::getenv("RYGT_TEST_LIST_WRITEBACK") != nullptr; // as in such a session
    all_pages_recent = test_lists && bound_program == 0x7dd8d7b6;
    struct RecentScope {
        bool& on;
        ~RecentScope() {
            on = false;
        }
    } recent_scope{all_pages_recent};
#endif
    BindStagesStable(pipeline->GetStages(), regs, true, b);
    u64 bound_regions = regions_taken_in; // PERF-GT7-833: a job without a plan of its own is bound anew when they change after this
    WritebacksAfterSide(b);
    if (in_async && std::ranges::any_of(b.sampled, [](const Native::ImageEntry* e) {
            const bool four_maps = e && ::Native::IsSunMapSide(e->info.size.width) && e->info.size.height == e->info.size.width &&
                                   e->info.resources.layers == 4 && e->info.resources.levels == 1; // PERF-GT7-399, PERF-SGT-499
            return e && (((e->info.size.width > 256 || e->info.size.height > 256) && !four_maps) ||
                         e->needs_upload.load(std::memory_order_relaxed));
        })) { // PERF-GT7-318: not the picture AsyncPictureOk looked at
        LOG_ERROR(Render_Vulkan, "PERF-GT7-318: another picture was bound; the compute queue is off from now on");
        AsyncCompute::enabled.store(false, std::memory_order_relaxed);
    }
    if (b.failed) {
        NATIVE_DIAGNOSTIC(++stats.skipped);
        return;
    }
    if (bound_program == 0xa39432c1) { // PERF-GT7-734
        static const bool sky_half = [] {
            const char* env = std::getenv("SHADGT_VR_SKY_HALF");
            return env && env[0] == '1';
        }();
        if (sky_half && RytyVr::SceneRuns() && !b.stored.empty() && b.stored[0] &&
            SkyRoundRests(cs_program.dim_x, cs_program.dim_y, cs_program.dim_z, b.stored[0]->info.guest_address,
                          b.stored[0]->write_version.load(std::memory_order_relaxed) == 0, frame)) {
            NATIVE_DIAGNOSTIC(++stats.skipped);
            return;
        }
    }
    if (tile_mode != 0 && b.stored.size() == 1 && b.stored[0]) { // PERF-GT7-734
        const auto& target = *b.stored[0];
        const auto tile = ShadowTileOf(pipeline->GetStage(Shader::SwStage::Compute), target, cs_program.dim_x, cs_program.dim_y);
        static u32 told = 0;
        if (told < 40) {
            ++told;
            std::fprintf(stderr, "[vr] shadow map tile: %ux%u groups into %llx %ux%u, %s %d,%d %ux%u, frame %llu\n", u32(cs_program.dim_x),
                         u32(cs_program.dim_y), (unsigned long long)target.info.guest_address, target.info.size.width, target.info.size.height,
                         tile ? "tile" : "not a tile as expected", tile ? tile->offset.x : 0, tile ? tile->offset.y : 0,
                         tile ? tile->extent.width : 0, tile ? tile->extent.height : 0, (unsigned long long)frame);
        }
        if (tile_dispatch && tile && ShadowTileReady(target)) shadow_tile = tile;
    }
    if (tile_dispatch && !shadow_tile) { // the whole copy after all
        tile_dispatch = false;
        for (const auto* stored : b.stored) {
            if (stored) SyncDepthTwin(*const_cast<Native::ImageEntry*>(stored));
        }
    }
    NoteSkippedReads(b, &pipeline->GetStage(Shader::SwStage::Compute)); // FIX-SGT-048
    ReadFillShader(pipeline->GetStage(Shader::SwStage::Compute), b); // NAT-120
    const bool image_work = device->PendingImageInit() || registry->HasPendingUploads();
#ifdef RYGT_VR_DEV
    if (RyVr::g_times_on.load(std::memory_order_relaxed)) {
        const auto& cs = pipeline->GetStage(Shader::SwStage::Compute);
        std::string pictures;
        for (const auto* e : b.sampled) if (e) pictures += fmt::format(" r{}x{}", e->info.size.width, e->info.size.height);
        for (const auto* e : b.stored) if (e) pictures += fmt::format(" W{}x{}", e->info.size.width, e->info.size.height);
        std::fprintf(stderr, "[asc] q%d %llx %ux%ux%u buffers %zu%s dma%d push%d%s\n", int(AmdGpu::t_guest_dispatch.queue),
                     (unsigned long long)cs.pgm_hash, u32(cs_program.dim_x), u32(cs_program.dim_y), u32(cs_program.dim_z),
                     b.buffers.size(), b.writes_buffers ? "w" : "", int(cs.uses_dma), int(image_work), pictures.c_str());
    }
#endif
#if !defined(NDEBUG)
    {
        // DIAG-GTS-452: what "image work recorded" is, for listed programs' dispatches.
        std::scoped_lock lock{g_barrier_stats_mutex};
        if (device->PendingImageInit()) ++g_dispatch_work[0];
        if (registry->HasPendingUploads()) ++g_dispatch_work[1];
        if (s.resource_recording_serial != work_before) {
            ++g_dispatch_work[2];
            ++g_dispatch_work_sites[g_last_barrier_line];
        }
        ++g_dispatch_work[3];
    }
#endif
    if (!side.taken) PrepareImages(); // (PERF-SGT-496: no pictures in a job of the second queue)
    for (unsigned attempt = 0; attempt < 4 && ((b.region_writeback && !RegionPlanValid(*b.region_writeback)) ||
                                               (b.joins_writeback && bound_regions != regions_taken_in)); ++attempt) {
        b.Clear();
        b.push = UserData(regs);
        BindStagesStable(pipeline->GetStages(), regs, true, b);
        bound_regions = regions_taken_in;
        if (b.failed) return;
        WritebacksAfterSide(b);
        if (b.failed) return;
        ReadFillShader(pipeline->GetStage(Shader::SwStage::Compute), b);
        if (!side.taken) PrepareImages();
    }
    if (b.region_writeback) ValidateRegionPlan(*b.region_writeback);
    const u64 program = pipeline->GetStage(Shader::SwStage::Compute).pgm_hash;
    // PERF-SGT-496: on the second queue what was recorded for this job ran before the whole list.
    const bool recorded = !side.taken && (image_work || s.resource_recording_serial != work_before);
    side.Enter();
    bind_phase.reset();
    Native::OrderedTiming::NoteResolve(recorded); // DIAG-SGT-023
    Native::OrderedTiming::Scope encode_phase{Native::OrderedTiming::EncodePhase};
    const std::optional<u64> texel = b.stored.size() == 1
        ? SameTexelKey(pipeline->GetStage(Shader::SwStage::Compute), b.image_entries)
        : std::nullopt;
    bool run_barrier = RunNeedsBarrier(s, b, pipeline->GetStage(Shader::SwStage::Compute), recorded, texel);
    // PERF-GT7-758: a face of the sky cube need not wait for the others. What the faces read was waited for by the barrier
    // before the first one, and nothing but faces came since.
    const auto sky_face = b.stored.size() == 1 && b.stored[0] && !b.writes_buffers
                              ? SkyFaceOf(pipeline->GetStage(Shader::SwStage::Compute), cs_program.dim_z,
                                          [this](VAddr at, u64 size) { return r.IsMapped(at, size); })
                              : std::nullopt;
    if (run_barrier && sky_face && s.sky_faces != 0 && s.sky_cube == b.stored[0] && !(s.sky_faces >> *sky_face & 1) &&
        s.run_program == program && s.run_commands == s.commands && s.run_serial == s.resource_recording_serial &&
        !recorded && writebacks.empty() && !s.buffers_written.foreign && s.attach_dirty.entries.empty() &&
        std::ranges::none_of(b.sampled, [&](const Native::ImageEntry* e) {
            const auto& cube = b.stored[0]->info;
            return e && e->info.guest_address < cube.guest_address + cube.guest_size &&
                   cube.guest_address < e->info.guest_address + e->info.guest_size;
        })) {
        run_barrier = false;
    }
    // PERF-GT7-866 (SHADGT_VR_SKY_FIRST=0: off): the first face may have run without a barrier itself, beside a job that wrote no
    // picture; it forgot itself then, and the second one waited.
    static const bool first_counts = [] { const char* env = std::getenv("SHADGT_VR_SKY_FIRST"); return !(env && env[0] == '0'); }();
    if (!sky_face || (!run_barrier && s.sky_faces == 0 && !(first_counts && s.written.entries.empty()))) {
        s.sky_faces = 0;
    } else {
        s.sky_faces = (run_barrier ? 0 : s.sky_faces) | 1u << *sky_face;
    }
    s.sky_cube = s.sky_faces ? b.stored[0] : nullptr;
    // PERF-GT7-867: a job that makes levels of one face of a cube need not wait for those of the other faces: the same picture
    // now, but other levels and layers of it. What the first of them read was waited for by the barrier before it.
    const bool cube_job = !b.cube_parts.empty() && b.cube_parts.size() == b.sampled.size() + b.stored.size() && !b.writes_buffers &&
                          !pipeline->GetStage(Shader::SwStage::Compute).uses_dma;
    const bool cube_goes_on = cube_job && !s.cube_run.empty() && s.run_program == program && s.run_commands == s.commands &&
                              s.run_serial == s.resource_recording_serial && !recorded && writebacks.empty() &&
                              !s.buffers_written.foreign && s.attach_dirty.entries.empty();
    if (run_barrier && cube_goes_on && std::ranges::none_of(b.cube_parts, [&](const CubePart& part) {
            return std::ranges::any_of(s.cube_run, [&](const CubePart& other) {
                return part.entry == other.entry && part.range.mip == other.range.mip && part.range.layer == other.range.layer &&
                       (part.stored >= 0 || other.stored >= 0);
            });
        })) {
        run_barrier = false;
    }
#ifdef RYGT_VR_DEV
    if (cube_job) ++CubeInPlace::g_counts.jobs, CubeInPlace::g_counts.free += !run_barrier;
#endif
    if (!cube_job || run_barrier || !cube_goes_on) s.cube_run.clear();
    // (Without a barrier and not going on, what came before is not known: the next one waits.)
    if (cube_job && (run_barrier || cube_goes_on)) {
        if (s.cube_run.size() + b.cube_parts.size() <= s.cube_run.capacity()) {
            s.cube_run.insert(s.cube_run.end(), b.cube_parts.begin(), b.cube_parts.end());
        } else {
            s.cube_run.clear();
        }
    }
#ifdef RYGT_VR_DEV
    if (RyVr::g_times_on.load(std::memory_order_relaxed)) { // DIAG-GT7-819: what orders it after the one before
        std::string buffers;
        const auto& cs = pipeline->GetStage(Shader::SwStage::Compute);
        for (const auto& desc : cs.buffers) {
            if (desc.IsSpecial()) continue;
            const auto sharp = desc.GetSharp(cs);
            const VAddr at = sharp.base_address;
            const u64 bytes = std::min<u64>(sharp.GetSize(), 64_MB);
            const auto mirror = at && bytes ? FirstMirror(at) : mirrors.end();
            buffers += fmt::format(" {}{:x}+{:x}:{}", desc.is_written ? "W" : "r", at, sharp.GetSize(),
                                   !at || !bytes ? '-' : RegionOver(at, bytes) ? 'R' : FrameShadow(at) ? 'F'
                                   : mirror != mirrors.end() && mirror->second.begin <= at && mirror->second.end >= at + bytes ? 'M' : 'G');
        }
        std::fprintf(stderr, "[ascb] q%d %llx %s%s%s%s%s async %d%s\n", int(AmdGpu::t_guest_dispatch.queue), (unsigned long long)program, run_barrier ? "BARRIER" : "none",
                     AmdGpu::t_guest_dispatch.unsynced ? " unsynced" : "", recorded ? " recorded" : "", writebacks.empty() ? "" : " writebacks",
                     s.run_commands == s.commands && s.run_serial == s.resource_recording_serial ? "" : " serial", int(in_async), buffers.c_str());
    }
#endif
    if (b.joins_writeback && (run_barrier || !s.open_writeback || !RegionPlanValid(*s.open_writeback))) { // a round of its own after all
        b.joins_writeback = false;
        b.region_writeback = std::make_shared<WritebackPlan>();
        if (!PrepareRegionWriteback(*b.region_writeback, std::span<const std::pair<VAddr, u64>>{b.gpu_writes.data(), b.gpu_writes.size()}, true)) {
            b.failed = true;
            NATIVE_DIAGNOSTIC(++stats.skipped);
            return;
        }
    }
    run_barrier |= s.open_writeback && !b.joins_writeback; // (which records it)
    run_barrier |= lent_counters.lent; // PERF-GT7-853
    if (run_barrier) {
        if (s.open_writeback || !ComputeBarrier(s, recorded)) GlobalBarrier(); // PERF-GT7-319
    } else {
        EndRendering();
    }
    if (program == 0x5972569e || program == 0x9c199f98) ClearCullCounters(pipeline->GetStage(Shader::SwStage::Compute), program, s); // FIX-GT7-785
#ifdef RYGT_VR_DEV
    // DIAG-GT7-457: the counters before and after the culling, and the arguments made of them.
    const auto cull_copy = [&](u32 kind, bool written, u32 stride) {
        const auto& stage = pipeline->GetStage(Shader::SwStage::Compute);
        std::optional<AmdGpu::Buffer> found;
        for (const auto& desc : stage.buffers) {
            if (desc.IsSpecial() || desc.is_written != written) continue;
            const auto sharp = desc.GetSharp(stage);
            if (sharp.GetStride() != stride || !sharp.base_address || !sharp.GetSize()) continue;
            if (!found || sharp.GetSize() < found->GetSize()) found = sharp;
        }
        if (!found) return;
        if (!CullWatch::g_none) CullWatch::g_none = device->CreateBuffer({.size = u64{CullWatch::SlotSize} * CullWatch::Slots,
            .usage = Native::Rhi::BufferUsageStorage | Native::Rhi::BufferUsageTransferDst, .memory = Native::Rhi::MemoryKind::Readback, .name = "cull watch"});
        const u32 size = std::min<u64>(found->GetSize(), CullWatch::SlotSize) & ~3u;
        const auto from = GuestBuffer(found->base_address, size, false);
        if (!from || !CullWatch::g_none || !CullWatch::g_none->Mapped() || CullWatch::g_copies.size() >= CullWatch::Slots) return;
        const u32 slot = CullWatch::g_next++ % CullWatch::Slots;
        s.cmd.copyBuffer(from->first, vk::Buffer{Handle<VkBuffer_T>(CullWatch::g_none->NativeHandle())},
                         vk::BufferCopy{.srcOffset = from->second, .dstOffset = u64{slot} * CullWatch::SlotSize, .size = size});
        CullWatch::g_copies.push_back({slot, kind, r.scheduler.CurrentTick() + 1, frame, CullWatch::g_round, CullWatch::g_groups, VAddr(found->base_address), size});
        if (kind == 2) CullWatch::g_ranges[CullWatch::g_range++ % CullWatch::g_ranges.size()] = {VAddr(found->base_address), found->GetSize(), frame, CullWatch::g_round, from->first, from->second};
        if (kind == 1) CullWatch::g_counters = {VAddr(found->base_address), found->GetSize(), frame, CullWatch::g_round, from->first, from->second};
    };
    static const bool cull_watch = std::getenv("RYGT_CULL_WATCH") != nullptr;
    if (cull_watch && !in_async) {
        if (CullWatch::Is(program) || u32(program) == u32(CullWatch::Fill)) CullWatch::Order(program, run_barrier, AmdGpu::t_guest_dispatch.unsynced);
        if (program == CullWatch::Cull) {
            if (CullWatch::g_none) CullWatch::Read(CullWatch::g_none->Mapped(), r.scheduler.GetWorkSemaphore()->KnownGpuTick(), frame);
            CullWatch::Reused(*r.scheduler.GetWorkSemaphore(), frame);
            ++CullWatch::g_round, CullWatch::g_groups = cs_program.dim_x;
            cull_copy(0, true, 8);
        } else if (program == CullWatch::Sum) {
            cull_copy(1, true, 8);
        } else if (program == CullWatch::Args) {
            for (const auto& desc : pipeline->GetStage(Shader::SwStage::Compute).buffers)
                if (!desc.IsSpecial() && !desc.is_written) CullWatch::Counters(VAddr(desc.GetSharp(pipeline->GetStage(Shader::SwStage::Compute)).base_address), frame);
        }
    }
#endif
    s.run_texels.Note(texel ? b.stored[0]->info.guest_address : 0, texel, !b.stored.empty());
    if (IsSameTexelProgram(program)) {
        for (const auto* entry : b.sampled) {
            if (entry && !(texel && entry->info.guest_address == b.stored[0]->info.guest_address &&
                           entry->info.guest_size == b.stored[0]->info.guest_size)) {
                s.run_texels.NoteRead(entry->info.guest_address, entry->info.guest_size);
            }
        }
    }
    // Intrusive opt-in diagnostic. Submit the bound input copy and wait before
    // recording this dispatch; shader and loop bounds are never modified.
#if !defined(NDEBUG)
    const auto& diag_cs = pipeline->GetStage(Shader::SwStage::Compute);
    static const u64 capture_budget = [] {
        const char* p=std::getenv("SHADGT_A82_GPU_CAPTURE");
        return p && *p ? std::min<u64>(std::strtoull(p,nullptr,0),256) : u64{0};
    }();
    static const u64 capture_from = [] {
        const char* p=std::getenv("SHADGT_A82_GPU_CAPTURE_FROM_FRAME");
        return p && *p ? std::strtoull(p,nullptr,0) : u64{0};
    }();
    static u64 captures=0;
    // PERF-GTS-389: read once. Asked at every dispatch it was 1.4% of the recorder's CPU time
    // in a race at Tokyo (8,000 dispatches a second; getenv takes a lock and walks the block).
    static const char* const forced_descriptor=std::getenv("SHADGT_A82D2FE_DESCRIPTOR_ONLY");
    const bool after_race_ready=A82CaptureAfterRace();
    if (after_race_ready && capture_budget && captures < capture_budget && frame >= capture_from &&
        diag_cs.pgm_hash == 0xa82d2fe && forced_descriptor && forced_descriptor[0]=='1' &&
        !diag_cs.buffers.empty() && !diag_cs.buffers[0].IsSpecial() && !b.buffers.empty()) {
        constexpr u64 max_bytes=512;
        const u64 bytes = b.buffers[0].range == VK_WHOLE_SIZE || b.buffers[0].range < b.push.buf_offsets[0]
            ? 0 : std::min<u64>((b.buffers[0].range-b.push.buf_offsets[0]) & ~u64{3},max_bytes);
        const auto descriptor=b.buffers[0];
        const u64 adjust=b.push.buf_offsets[0];
        const bool valid=descriptor.buffer && bytes >= 332 && adjust % 4 == 0 &&
            descriptor.offset <= std::numeric_limits<u64>::max()-adjust-bytes &&
            (descriptor.range != VK_WHOLE_SIZE &&
             (descriptor.range >= adjust && descriptor.range-adjust >= bytes));
        auto readback=valid ? device->CreateBuffer({.size=bytes,
            .usage=Native::Rhi::BufferUsageTransferDst | Native::Rhi::BufferUsageStorage,
            .memory=Native::Rhi::MemoryKind::Readback, .name="a82 input diagnostic"}) : nullptr;
        if (readback && readback->Mapped()) {
            const u64 capture=++captures;
            const auto original_push=b.push;
            std::string push_words;
            std::array<u32,sizeof(original_push)/4> push{};
            std::memcpy(push.data(), &original_push, sizeof(original_push));
            for(u32 word:push) push_words += fmt::format(" {:08x}",word);
            s.cmd.copyBuffer(descriptor.buffer,
                vk::Buffer{Handle<VkBuffer_T>(readback->NativeHandle())},
                vk::BufferCopy{.srcOffset=descriptor.offset+adjust,.dstOffset=0,.size=bytes});
            const vk::MemoryBarrier2 to_host{
                .srcStageMask=vk::PipelineStageFlagBits2::eAllTransfer,
                .srcAccessMask=vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask=vk::PipelineStageFlagBits2::eHost,
                .dstAccessMask=vk::AccessFlagBits2::eHostRead};
            s.cmd.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount=1,.pMemoryBarriers=&to_host});
            Splice();
            r.scheduler.Finish();
            readback->Invalidate(0,bytes);
            std::array<u32,128> words{};
            std::memcpy(words.data(),readback->Mapped(),bytes);
            std::string raw; for(u64 i=0;i<bytes/4;++i) raw+=fmt::format(" {:08x}",words[i]);
            LOG_WARNING(Render_Vulkan,
                "DIAG-A82 GPU-PRE-DISPATCH capture={} frame={} groups={}x{}x{} "
                "descriptor={:#x} offset={} range={} adjust={} bytes={} n={} push:{} words:{}",
                capture,frame,cs_program.dim_x,cs_program.dim_y,cs_program.dim_z,
                reinterpret_cast<u64>(static_cast<VkBuffer>(descriptor.buffer)),
                descriptor.offset,descriptor.range,adjust,bytes,words[72],push_words,raw);
            LOG_WARNING(Render_Vulkan,
                "DIAG-A82 GPU-METADATA capture={} local={}x{}x{} lds_per_group={} bound_lds_range={}",
                capture,cs_program.num_thread_x.full,cs_program.num_thread_y.full,
                cs_program.num_thread_z.full,cs_program.SharedMemSize(),
                b.buffers.size()>2 ? b.buffers[2].range : u64{0});
            for(size_t i=0;i<b.images.size();++i) {
                const auto& d=b.images[i];
                LOG_WARNING(Render_Vulkan,"DIAG-A82 GPU-METADATA capture={} bound_image={} view={:#x} sampler={:#x} layout={}",
                    capture,i,reinterpret_cast<u64>(static_cast<VkImageView>(d.imageView)),
                    reinterpret_cast<u64>(static_cast<VkSampler>(d.sampler)),u32(d.imageLayout));
            }
            for(size_t i=0;i<diag_cs.images.size();++i) {
                const auto sharp=diag_cs.images[i].GetSharp(diag_cs);
                std::array<u32,sizeof(sharp)/4> raw_sharp{};
                std::memcpy(raw_sharp.data(),&sharp,sizeof(sharp));
                std::string text;for(u32 word:raw_sharp)text+=fmt::format(" {:08x}",word);
                LOG_WARNING(Render_Vulkan,"DIAG-A82 GPU-METADATA capture={} image_sharp={} words:{}",capture,i,text);
            }
            for(size_t i=0;i<diag_cs.samplers.size();++i) {
                const auto sharp=diag_cs.samplers[i].GetSharp(diag_cs);
                std::array<u32,sizeof(sharp)/4> raw_sharp{};
                std::memcpy(raw_sharp.data(),&sharp,sizeof(sharp));
                std::string text;for(u32 word:raw_sharp)text+=fmt::format(" {:08x}",word);
                LOG_WARNING(Render_Vulkan,"DIAG-A82 GPU-METADATA capture={} sampler_sharp={} words:{}",capture,i,text);
            }
            // Splice retires upload chunks. Rebuild all bindings in a fresh stream;
            // the subsequent descriptor can differ, so this is a pre-rebind snapshot.
            Begin();
            b.Clear();
            b.push=UserData(regs);
            BindStagesStable(pipeline->GetStages(),regs,true,b);
            if (b.failed) { NATIVE_DIAGNOSTIC(++stats.skipped); return; }
            WritebacksAfterSide(b);
            if (b.failed) { NATIVE_DIAGNOSTIC(++stats.skipped); return; }
            PrepareImages();
            GlobalBarrier();
            const auto rebound=b.buffers.empty()?vk::DescriptorBufferInfo{}:b.buffers[0];
            // Only replace when the entire original logical descriptor was copied.
            // This does not rely on the hash identifying a particular SPIR-V variant.
            const char* freeze_env=std::getenv("SHADGT_A82_FREEZE_CAPTURE");
            const bool frozen=freeze_env && freeze_env[0]=='1' && !b.buffers.empty() &&
                !diag_cs.buffers[0].is_written && descriptor.range-adjust == bytes;
            if (frozen) {
                b.buffers[0]={Handle<VkBuffer_T>(readback->NativeHandle()),0,bytes};
                b.push.buf_offsets[0]=0;
                s.keep.push_back(std::move(readback)); // retained until this command list completes
            }
            std::array<u32,sizeof(b.push)/4> effective_push{};
            std::memcpy(effective_push.data(),&b.push,sizeof(b.push));
            std::string effective;for(u32 word:effective_push)effective+=fmt::format(" {:08x}",word);
            LOG_WARNING(Render_Vulkan,
                "DIAG-A82 POST-REBIND capture={} descriptor={:#x} offset={} range={} adjust={} frozen={} push:{}",
                capture,reinterpret_cast<u64>(static_cast<VkBuffer>(rebound.buffer)),
                rebound.offset,rebound.range,b.push.buf_offsets[0],frozen,effective);
        } else {
            LOG_WARNING(Render_Vulkan,"DIAG-A82 GPU input capture skipped: invalid descriptor or readback allocation");
            captures=capture_budget; // avoid repeating a failed diagnostic every dispatch
        }
    }
#endif
    // Wait for an existing non-rendering boundary: never restart a clear pass for diagnostics.
    if(SceneTrace::Id() && !SceneTrace::state.attempted && !s.rendering) {
        const auto families=r.instance.GetPhysicalDevice().getQueueFamilyProperties();
        const u32 family=r.instance.GetGraphicsQueueFamilyIndex();
        SceneTrace::Prepare(r.instance.GetDevice(),s.cmd,
            family<families.size()?families[family].timestampValidBits:0,
            r.instance.GetPhysicalDevice().getProperties().limits.timestampPeriod);
    }
#if !defined(NDEBUG)
    scene_trace.Programs(pipeline->GetStage(Shader::SwStage::Compute).pgm_hash);
#endif
    if (b.region_writeback) {
        ValidateRegionPlan(*b.region_writeback);
        ApplyRegionWritebackFallback(*b.region_writeback);
        RecordRegionSnapshots(b.region_writeback);
    }
    if(SceneTrace::Id())r.FrameDumpEvent(fmt::format("scene-compute id={} cs={:#x} groups={}x{}x{} threads={}x{}x{} host_subgroup={}",SceneTrace::Id(),pipeline->GetStage(Shader::SwStage::Compute).pgm_hash,cs_program.dim_x,cs_program.dim_y,cs_program.dim_z,cs_program.num_thread_x.full,cs_program.num_thread_y.full,cs_program.num_thread_z.full,r.instance.SubgroupSize()));
    SceneTrace::GpuBegin(s.cmd);
    const CmdBuf cmdbuf{s.cmd};
    bool transferred = false;
    const auto& cs = pipeline->GetStage(Shader::SwStage::Compute);
    if (!b.region_writeback && b.fill_arguments_snapshot && b.fill_pattern && b.fill_size != 0 &&
        cs.pgm_hash == 0x8aa6e00c && cs.flattened_ud_buf.size() > 2 &&
        cs_program.dim_y == 1 && cs_program.dim_z == 1 &&
        cs_program.start_x == 0 && cs_program.start_y == 0 && cs_program.start_z == 0 &&
        cs_program.num_thread_x.full == 256 && cs_program.num_thread_y.full == 1 &&
        cs_program.num_thread_z.full == 1) {
        const auto& words = *b.fill_arguments_snapshot;
        // This shader writes two 256-word halves per group. Require the complete
        // range, with equal argument/output bounds. Two-word patterns use the
        // existing bounded GPU pattern cache; no fill or invalidation is omitted.
        if (words[2] == cs.flattened_ud_buf[2] &&
            b.fill_size == u64(words[2]) * 4 && u64(cs_program.dim_x) * 512 >= words[2] &&
            (b.fill_address & 3) == 0 && RegionOver(b.fill_address, b.fill_size)) {
            if (const auto target = GuestBuffer(b.fill_address, b.fill_size, true);
                target && (target->second & 3) == 0) {
                if (words[0] == words[1]) {
                    cmdbuf.fillBuffer(target->first, target->second, b.fill_size, words[0]);
                    transferred = true;
                } else if (const auto* pattern = PatternBuffer(words[0], words[1], b.fill_size);
                           pattern && pattern->Size() >= b.fill_size) {
                    cmdbuf.copyBuffer(vk::Buffer{Handle<VkBuffer_T>(pattern->NativeHandle())},
                                     target->first, vk::BufferCopy{.srcOffset = 0,
                                         .dstOffset = target->second, .size = b.fill_size});
                    transferred = true;
                }
            }
        }
    }
    static const bool gt7_fill = [] {
        const char* env = std::getenv("SHADGT_GT7_FILL_TRANSFER");
        return env && env[0] == '1';
    }();
    if (gt7_fill && !transferred && !b.region_writeback && u32(cs.pgm_hash) == 0x8a360b66u && b.fill_pattern &&
        (*b.fill_pattern)[0] == (*b.fill_pattern)[1] && b.fill_size >= 1_MB && (b.fill_address & 3) == 0 &&
        (b.fill_size & 3) == 0 && cs_program.dim_y == 1 && cs_program.dim_z == 1 && cs_program.start_x == 0 &&
        cs_program.num_thread_x.full == 256 && u64(cs_program.dim_x) * 2048 >= b.fill_size &&
        RegionOver(b.fill_address, b.fill_size)) {
        if (const auto target = GuestBuffer(b.fill_address, b.fill_size, true); target && (target->second & 3) == 0) {
            cmdbuf.fillBuffer(target->first, target->second, b.fill_size, (*b.fill_pattern)[0]);
            transferred = true;
        }
    }
    if (!transferred) {
        // FIX-SGT-193: a compute pipeline without a handle is never bound (RyGT #124: the A750
        // crashed in the driver's bind); the dispatch is skipped, once logged.
        if (!pipeline->Handle()) {
            static std::atomic<bool> logged{};
            if (!logged.exchange(true)) {
                LOG_ERROR(Render_Vulkan,
                          "FIX-SGT-193: compute pipeline of cs {:#x} has no handle; its dispatches "
                          "are skipped",
                          cs.pgm_hash);
            }
            NATIVE_DIAGNOSTIC(++stats.skipped);
            SceneTrace::GpuEnd(s.cmd);
            return;
        }
        // FIX-SGT-193: on Intel (or with SHADGT_FLOAT64=0), the first bind of each compute program
        // is logged (first 400) with the pipeline key the build lines name, and the program bound
        // last is kept for the GPU-thread fault line: a crash in the driver's bind names it.
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-356: diagnostics builds only
        Shader::LastComputeBindProgram().store(cs.pgm_hash, std::memory_order_relaxed);
#endif
        if (r.instance.IsIntel() || !r.GetPipelineCache().GetProfile().support_float64) {
            static std::mutex seen_mutex;
            static std::unordered_set<u64> seen;
            std::scoped_lock seen_lock{seen_mutex};
            if (seen.size() < 400 && seen.insert(cs.pgm_hash).second) {
                LOG_INFO(Render_Vulkan,
                         "FIX-SGT-193: first bind of compute program {:#x} (pipeline {:#x}), "
                         "64-bit floats {}",
                         cs.pgm_hash, pipeline->KeyHash(), cs.uses_fp64);
            }
        }
        // PERF-GT7-834: a compute list's jobs are handed to the command thread together, as draws are (PERF-SGT-463,
        // PERF-GT7-414). It is submitted by a control command, which hands over all that is held. (The lane's ring,
        // PERF-GT7-832, is handed over by PushLane; a thread holds one ring at a time.)
        struct RingHold {
            CommandRing* ring;
            explicit RingHold(CommandRing* ring_) : ring{ring_} {
                if (ring) ring->Hold();
            }
            ~RingHold() {
                if (ring) ring->Release();
            }
            RingHold(const RingHold&) = delete;
            RingHold& operator=(const RingHold&) = delete;
        } ring_hold{in_async && !PerFrameShadow::lane ? r.scheduler.CommandThreadRing() : nullptr};
        // FIX-188: Intel Arc (#65) binds the pipeline every time (tile work runs between).
        s.pipelines.Compute(pipeline->Handle(), r.instance.IsIntel(), [&] {
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline->Handle());
        });
        // CPU guest bytes may differ from the GPU descriptor; label accordingly.
#if !defined(NDEBUG)
        static const bool capture_a82 = [] {
            const char* p = std::getenv("SHADGT_A82_INPUT_DIAG"); return p && p[0] == '1';
        }();
        if (capture_a82 && cs.pgm_hash == 0xa82d2fe && !cs.buffers.empty() &&
            !cs.buffers[0].IsSpecial() && !b.buffers.empty()) {
            const auto sharp = cs.buffers[0].GetSharp(cs);
            const u64 base = sharp.base_address, size = sharp.GetSize();
            std::array<u32, 80> words{};
            const bool readable = base && size >= sizeof(words) &&
                Core::RytyMemory::GuardedCopy(words.data(),
                    reinterpret_cast<const void*>(base), sizeof(words));
            static u64 serial = 0;
            static u32 last_n = ~u32{0};
            static u64 last_base = ~u64{0};
            static bool last_readable = false;
            const u64 number = ++serial;
            const u32 n = readable ? words[72] : 0;
            if (number <= 4 || number % 300 == 0 || base != last_base ||
                readable != last_readable || (readable && n != last_n)) {
                last_n = n; last_base = base; last_readable = readable;
                const auto& descriptor = b.buffers[0];
                std::string raw;
                if (readable) for (u32 word : words) raw += fmt::format(" {:08x}", word);
                LOG_WARNING(Render_Vulkan,
                    "DIAG-A82 CPU-GUEST-NOT-GPU frame={} serial={} groups={}x{}x{} "
                    "buffer0={:#x}+{:#x} region={} readable={} n={} gpu_buffer={:#x} "
                    "gpu_offset={} gpu_range={} push_offset={} words:{}",
                    frame, number, cs_program.dim_x, cs_program.dim_y, cs_program.dim_z,
                    base, size, RegionOver(base, size) != nullptr, readable, n,
                    reinterpret_cast<u64>(static_cast<VkBuffer>(descriptor.buffer)),
                    descriptor.offset, descriptor.range, b.push.buf_offsets[0], raw);
                for (size_t i=0; i<b.images.size(); ++i) {
                    const auto& d = b.images[i];
                    LOG_WARNING(Render_Vulkan, "DIAG-A82 bound_image={} view={:#x} sampler={:#x} layout={}",
                        i, reinterpret_cast<u64>(static_cast<VkImageView>(d.imageView)),
                        reinterpret_cast<u64>(static_cast<VkSampler>(d.sampler)), u32(d.imageLayout));
                }
                for (size_t i=0; i<cs.samplers.size(); ++i) {
                    const auto sharp_sampler=cs.samplers[i].GetSharp(cs);
                    std::array<u32, sizeof(sharp_sampler)/sizeof(u32)> data{};
                    std::memcpy(data.data(), &sharp_sampler, sizeof(sharp_sampler));
                    std::string sampler_words;
                    for (u32 word : data) sampler_words += fmt::format(" {:08x}", word);
                    LOG_WARNING(Render_Vulkan, "DIAG-A82 sampler={} words:{}", i, sampler_words);
                }
                for (size_t i=0; i<cs.images.size(); ++i) {
                    const auto image = cs.images[i].GetSharp(cs);
                    LOG_WARNING(Render_Vulkan,
                        "DIAG-A82 image={} guest={:#x} {}x{} layers={}-{} type={} fmt={}/{}",
                        i, image.Address(), image.width+1, image.height+1,
                        u32(image.base_array), u32(image.last_array), u32(image.GetType()),
                        u32(image.GetDataFmt()), u32(image.GetNumberFmt()));
                }
            }
        }
        // Opt-in: when buffer0 is an upload chunk, its already-copied bytes are
        // the bound snapshot, unlike a second read of mutable guest memory.
        static const bool inspect_snapshot=[] {
            const char* p=std::getenv("SHADGT_A82_INPUT_DIAG"); return p && p[0]=='1';
        }();
        if (inspect_snapshot && cs.pgm_hash==0xa82d2fe && !b.buffers.empty()) {
            constexpr u64 wanted=336;
            const auto info=b.buffers[0]; const u64 adjust=b.push.buf_offsets[0];
            bool found=false;
            for (const auto& chunk:s.chunks) {
                if (!chunk.buffer || !chunk.buffer->Mapped() ||
                    vk::Buffer{Handle<VkBuffer_T>(chunk.buffer->NativeHandle())}!=info.buffer ||
                    info.offset>chunk.buffer->Size() || adjust>chunk.buffer->Size()-info.offset ||
                    wanted>chunk.buffer->Size()-info.offset-adjust ||
                    info.range==VK_WHOLE_SIZE || info.range<adjust || wanted>info.range-adjust) continue;
                std::array<u32,84> copied{};
                std::memcpy(copied.data(),chunk.buffer->Mapped()+info.offset+adjust,wanted);
                static u64 serial=0;static u32 last=~u32{0};static u64 last_base=~u64{0};
                const u64 number=++serial;
                const u64 base=cs.buffers.empty() || cs.buffers[0].IsSpecial()
                    ? 0 : cs.buffers[0].GetSharp(cs).base_address;
                if (number<=4 || number%300==0 || copied[72]!=last || base!=last_base) {
                    last=copied[72];last_base=base;std::string raw;
                    for(u32 word:copied)raw+=fmt::format(" {:08x}",word);
                    LOG_WARNING(Render_Vulkan,
                        "DIAG-A82 UPLOAD-SNAPSHOT frame={} serial={} guest={:#x} n={} buffer={:#x} offset={} adjust={} words:{}",
                        frame,number,base,copied[72],reinterpret_cast<u64>(static_cast<VkBuffer>(info.buffer)),
                        info.offset,adjust,raw);
                }
                found=true;break;
            }
            if (!found) {
                static std::atomic<u64> missing{};const auto n=++missing;
                if(n<=4 || n%300==0)LOG_WARNING(Render_Vulkan,
                    "DIAG-A82 UPLOAD-SNAPSHOT-UNAVAILABLE frame={} count={} descriptor={:#x}",
                    frame,n,reinterpret_cast<u64>(static_cast<VkBuffer>(info.buffer)));
            }
        }
    #endif
    PushBindings(*pipeline, vk::PipelineBindPoint::eCompute, b);
        if (Native::GpuCheckpoints::Requested()) {
            const auto hash = cs.pgm_hash, x = u64(cs_program.dim_x);
            const auto yz = u64(cs_program.dim_y) << 32 | cs_program.dim_z;
            const auto captured_frame = frame;
            s.cmd.Invoke([=](vk::CommandBuffer cmd) {
                Native::GpuCheckpoints::Record(static_cast<VkCommandBuffer>(cmd), 2, captured_frame, hash, x, yz);
            });
        }
        ProbeDispatch(pipeline->GetStage(Shader::SwStage::Compute), b, false); // DIAG-175
        // DIAG-SGT-473: the GPU's own record of starting and finishing this dispatch.
        const u32 gpu_marker =
            GpuMarkers::On()
                ? GpuMarkers::Begin(s.cmd, GpuMarkers::Kind::Dispatch, frame, 0,
                                    pipeline->GetStages(),
                                    u64(cs_program.dim_x & 0x1fffff) |
                                        u64(cs_program.dim_y & 0x1fffff) << 21 |
                                        u64(cs_program.dim_z & 0x1fffff) << 42)
                : 0;
        const bool lent = lent_counters.lent && !b.failed; // PERF-GT7-853
        if (lent) FetchCounters(s);
        // PERF-SGT-478: never with the tables of the dispatch before (PushBindings failed).
        if (!b.failed) cmdbuf.dispatch(cs_program.dim_x, cs_program.dim_y, cs_program.dim_z);
        if (lent) ReturnCounters(s);
        if (gpu_marker) GpuMarkers::End(s.cmd, gpu_marker);
        if (pipeline->GetStage(Shader::SwStage::Compute).pgm_hash == GridLastProgram) {
            GridScratch(nullptr, 0, 0); // PERF-SGT-284: the pass is done
        }
        GpuNote(s, [&](std::string& note) { // DIAG-GT7-749
            note += fmt::format(" cs {:x} {}x{}x{}", program, u32(cs_program.dim_x), u32(cs_program.dim_y), u32(cs_program.dim_z));
            for (const auto* stored : b.stored) {
                if (stored) note += fmt::format(">{:x} {}x{}l{}", stored->info.guest_address, stored->info.size.width, stored->info.size.height,
                                                stored->info.resources.layers);
            }
        });
        if (GpuSegment* seg = GpuSeg()) { // DIAG-GT7-001
            ++seg->dispatches;
            const u64 groups = u64(cs_program.dim_x) * cs_program.dim_y * cs_program.dim_z;
            if (groups > seg->max_groups) {
                seg->max_groups = groups;
                seg->max_groups_cs = pipeline->GetStage(Shader::SwStage::Compute).pgm_hash;
            }
        }
#ifdef RYGT_VR_DEV
        if (in_async && s.gpu_timing) GpuTimeMark(s, __LINE__); // DIAG-GT7-819: when each job is done
#endif
        ProbeDispatch(pipeline->GetStage(Shader::SwStage::Compute), b, true); // DIAG-175
    }
    SceneTrace::GpuEnd(s.cmd);
    if(SceneTrace::Id())r.FrameDumpEvent(fmt::format("scene-compute-path id={} transfer_rewrite={}",SceneTrace::Id(),transferred));
    if (hold_round) HoldWriteback(s, b); // PERF-GT7-833
    NoteWrites(nullptr, b);
    if (shadow_tile) NoteShadowTile(*b.stored[0], *shadow_tile); // PERF-GT7-734
    for (const auto* stored : b.stored) {
        if (SeqTraced(stored)) {
            // DIAG-208 (diagnosis): with the flattened user data the shader reads its cube and
            // mip from (GT7's probe filter: dwords 8, 194 and 195).
            const auto& flat = pipeline->GetStage(Shader::SwStage::Compute).flattened_ud_buf;
            std::string words;
            for (const size_t at : {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 192, 193, 194, 195, 196, 197}) {
                words += at < flat.size() ? fmt::format(" [{}]{:08x}", at, flat[at])
                                          : std::string{};
            }
            LOG_WARNING(Render_Vulkan, "DIAG-208: frame {} dispatch cs {:#x} {}x{}x{} stored {:#x} "
                        "-> v{} @{} | flat{}", frame,
                        pipeline->GetStage(Shader::SwStage::Compute).pgm_hash, cs_program.dim_x,
                        cs_program.dim_y, cs_program.dim_z, stored->info.guest_address,
                        stored->write_version.load(), static_cast<const void*>(stored), words);
        }
    }
#ifdef RYGT_VR_DEV
    if (cull_watch && !in_async && program == CullWatch::Args) {
        GlobalBarrier();
        cull_copy(2, true, 20);
    }
#endif
    StripDispatch(b); // DIAG-173 (diagnosis)
#if !defined(NDEBUG)
    if (Native::g_dump_request.exchange(false)) {
        r.StartFrameDumpNow(); // FIX-156 (diagnosis): a watched fill
    }
#endif
    s.buffers_written = true; // what the dispatch wrote is seen after the next barrier
    s.buffers_written.foreign = false;
    NATIVE_DIAGNOSTIC(++stats.dispatches);
    ++s.commands;
    s.run_program = program;
    s.run_commands = s.commands;
    s.run_queue = AmdGpu::t_guest_dispatch.queue; // PERF-SGT-245
    s.run_serial = s.resource_recording_serial;
    if (repeated_job.check.waiting) CheckRepeatedJob(b, run_barrier);
    if (stamps) NoteJob(*pipeline, b, *stamps, rows_before); // PERF-GT7-835
    side.Leave(b);
#ifdef RYGT_VR_DEV
    if (cube_job && CubeInPlace::Checked()) { // PERF-GT7-867
        const auto parts = b.cube_parts; // (b may be the next one's, too)
        CheckCubeJob(*pipeline, regs, {parts.data(), parts.size()}, cs_program.dim_x, cs_program.dim_y, cs_program.dim_z);
    }
#endif
    ChunkFlushCheck();
    Report();
}

void NativeRenderer::DispatchIndirect(VAddr address, u32 offset, u32 size) {
    const RytyVr::Early::DispatchScope dispatching; // PERF-GT7-769
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::DispatchTotal}; // DIAG-SGT-023
    GpuMarkers::ResetInputs(); // DIAG-SGT-474
    YieldToMappingChanges(); // PERF-GTS-368
    std::scoped_lock lock{mutex};
    LeanTimer lean_timer{&Native::DrawTicks::dispatches, Native::MemoLeanDispatchTicks}; // PERF-SGT-472
    Native::MemoCount(Native::MemoLeanDispatches);
#if !defined(NDEBUG)
    SceneTrace::CpuScope scene_trace{r.FrameDumpCollecting(),frame,"dispatch-indirect"};
#endif
    if(SceneTrace::Id())r.FrameDumpEvent(fmt::format("scene-pass id={} kind=dispatch-indirect arguments={:#x}+{} bytes={}",SceneTrace::Id(),address,offset,size));
    AmdGpu::RecorderParts::Scope recorder_part{AmdGpu::RecorderParts::Part::Dispatches};
#if !defined(NDEBUG)
    t_timed = false; // OPT-001
#endif
    r.scheduler.PopPendingOperations();
    const ComputePipeline* pipeline = r.AcquireComputePipeline();
    if (!pipeline) {
        NATIVE_DIAGNOSTIC(++stats.no_pipeline);
        RytyVr::Events::Note("dispatch left out", g_bind_hash); // DIAG-GT7-777
#if !defined(NDEBUG) || defined(SHADGT_DIAGNOSTICS)
        if (r.FrameDumpActive() && r.FrameDumpCollecting()) { // DIAG-SGT-313
            const auto& cs = r.liverpool->DrawCsRegs();
            r.FrameDumpEvent(fmt::format("skipped dispatch (no pipeline): cs {:#x} indirect",
                                         cs.Address<u32*>() ? AmdGpu::GetParams(cs).hash : 0));
        }
#endif
        return;
    }
    const auto& regs = r.liverpool->DrawRegs();
#ifdef RYGT_VR_DEV
    if (RytyVr::LeaveProgramOut('c', pipeline->GetStage(Shader::SwStage::Compute).pgm_hash, frame)) return; // DIAG-GT7-348
#endif
    const AsyncScope async_scope{*this, &pipeline->GetStage(Shader::SwStage::Compute),
                                 address + offset, std::max<u32>(size, 12)}; // FEAT-GT7-300
    SideJob side{*this, *pipeline}; // PERF-SGT-496
    if (r.FrameDumpActive()) {
        r.FrameDumpDispatch(pipeline->GetStage(Shader::SwStage::Compute),
                            r.liverpool->DrawCsRegs(), true); // NAT-118
    }
    UiHires::Get().scale = 0.f;
    SyncUiReads(pipeline->GetStages());
    Stream& s = Begin();
    auto args = GuestBuffer(address + offset, std::max<u32>(size, 12), false);
    if (!args) {
        NATIVE_DIAGNOSTIC(++stats.skipped);
        return;
    }
    DrawBindings& b = NextBindings();
    b.Clear();
    b.push = UserData(regs);
    const u64 indirect_region_before = regions_taken_in;
    BindStagesStable(pipeline->GetStages(), regs, true, b);
    if (b.failed) {
        NATIVE_DIAGNOSTIC(++stats.skipped);
        return;
    }
    NoteSkippedReads(b, &pipeline->GetStage(Shader::SwStage::Compute)); // FIX-SGT-048
    if (regions_taken_in != indirect_region_before) {
        args = GuestBuffer(address + offset, std::max<u32>(size, 12), false);
        if (!args) {
            NATIVE_DIAGNOSTIC(++stats.skipped);
            return;
        }
    }
    WritebacksAfterSide(b);
    if (b.failed) return;
    if (!side.taken) PrepareImages();
    for (unsigned attempt = 0; b.region_writeback && !RegionPlanValid(*b.region_writeback) && attempt < 4; ++attempt) {
        b.Clear();
        b.push = UserData(regs);
        BindStagesStable(pipeline->GetStages(), regs, true, b);
        if (b.failed) return;
        WritebacksAfterSide(b);
        if (b.failed) return;
        if (!side.taken) PrepareImages();
    }
    if (b.region_writeback) ValidateRegionPlan(*b.region_writeback);
    side.Enter();
    GlobalBarrier();
    if (b.region_writeback) {
        ApplyRegionWritebackFallback(*b.region_writeback);
        RecordRegionSnapshots(b.region_writeback);
    }
    const CmdBuf cmdbuf{s.cmd};
    // FIX-188: Intel Arc (#65) binds the pipeline every time (tile work runs between).
    s.pipelines.Compute(pipeline->Handle(), r.instance.IsIntel(), [&] {
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline->Handle());
    });
    PushBindings(*pipeline, vk::PipelineBindPoint::eCompute, b);
    // Wait for an existing non-rendering boundary: never restart a clear pass for diagnostics.
    if(SceneTrace::Id() && !SceneTrace::state.attempted && !s.rendering) {
        const auto families=r.instance.GetPhysicalDevice().getQueueFamilyProperties();
        const u32 family=r.instance.GetGraphicsQueueFamilyIndex();
        SceneTrace::Prepare(r.instance.GetDevice(),s.cmd,
            family<families.size()?families[family].timestampValidBits:0,
            r.instance.GetPhysicalDevice().getProperties().limits.timestampPeriod);
    }
#if !defined(NDEBUG)
    scene_trace.Programs(pipeline->GetStage(Shader::SwStage::Compute).pgm_hash);
#endif
    if(SceneTrace::Id() && scene_indirect_args.size()<128) {
        if(!scene_indirect_buffer)scene_indirect_buffer=device->CreateBuffer({.size=128*16,.usage=Native::Rhi::BufferUsageTransferDst,.memory=Native::Rhi::MemoryKind::Readback,.name="scene indirect arguments"});
        if(scene_indirect_buffer && scene_indirect_buffer->Mapped()){
            const u64 target=scene_indirect_args.size()*16;
            s.cmd.copyBuffer(args->first,vk::Buffer{Handle<VkBuffer_T>(scene_indirect_buffer->NativeHandle())},vk::BufferCopy{.srcOffset=args->second,.dstOffset=target,.size=12});
            scene_indirect_args.push_back({SceneTrace::Id(),address,offset});
        } else r.FrameDumpEvent(fmt::format("scene-indirect-snapshot id={} skipped=allocation",SceneTrace::Id()));
    }else if(SceneTrace::Id())r.FrameDumpEvent(fmt::format("scene-indirect-snapshot id={} skipped=capacity",SceneTrace::Id()));
    SceneTrace::GpuBegin(s.cmd);
    // DIAG-SGT-473: the GPU's own record of starting and finishing this dispatch.
    const u32 gpu_marker =
        GpuMarkers::On() ? GpuMarkers::Begin(s.cmd, GpuMarkers::Kind::DispatchIndirect, frame, 0,
                                             pipeline->GetStages(), 0)
                         : 0;
    if (!b.failed) cmdbuf.dispatchIndirect(args->first, args->second); // PERF-SGT-478
    if (gpu_marker) GpuMarkers::End(s.cmd, gpu_marker);
    if (GpuSegment* seg = GpuSeg()) { // DIAG-GT7-001 (groups unknown here)
        ++seg->dispatches;
    }
    SceneTrace::GpuEnd(s.cmd);
    if (pipeline->GetStage(Shader::SwStage::Compute).pgm_hash == GridLastProgram) {
        GridScratch(nullptr, 0, 0); // PERF-SGT-284: the pass is done
    }
    NoteWrites(nullptr, b);
    StripDispatch(b); // DIAG-173 (diagnosis)
    s.buffers_written = true;
    NATIVE_DIAGNOSTIC(++stats.dispatches);
    ++s.commands;
    side.Leave(b);
    ChunkFlushCheck();
}

void NativeRenderer::ResolveDraw(const AmdGpu::Regs& regs) {
    if (UiHires::Enabled()) {
        ResolveUiDisplay(regs.color_buffers[0].Address(), true);
        ResolveUiDisplay(regs.color_buffers[1].Address(), false);
    }
    const VideoCore::TextureCache::ImageDesc src_desc{regs.color_buffers[0],
                                                      r.liverpool->DrawCbExtent(0)};
    const VideoCore::TextureCache::ImageDesc dst_desc{regs.color_buffers[1],
                                                      r.liverpool->DrawCbExtent(1)};
    Native::ImageEntry* src = registry->Find(src_desc.info, true, frame);
    Native::ImageEntry* dst =
        registry->Find(dst_desc.info, true, frame, true, src_desc.info.num_samples > 1);
    if (!src || !dst) {
        return;
    }
    // FIX-GT7-427: GT7 resolves the car mirrors' picture (1024x256, a layer an eye) one eye at a time. The
    // left eye's names one layer, for which Find makes a picture of its own beside the two-layer one that
    // the later passes draw into and the mirror's glass reads: the left eye's mirrors stayed dark.
    // SHADGT_VR_RESOLVE_LAYERS=0: as before.
    static const bool resolve_layers = [] {
        const char* env = std::getenv("SHADGT_VR_RESOLVE_LAYERS");
        return !(env && env[0] == '0');
    }();
    if (resolve_layers && RytyVr::InStereo() && dst->info.resources.layers == 1 && dst->info.resources.levels == 1 &&
        (src->info.resources.layers == 2 ||
         // FIX-GT7-823: GT7 1.73 draws the left eye's mirrors into a picture of one layer, 1.71 both eyes' into one of two.
         RytyVr::IsMirrorPicture(dst->info.size.width, dst->info.size.height, 2)) &&
        dst_desc.view_info.range.base.layer == 0) {
        const auto& one = dst->info;
        if (Native::ImageEntry* both = registry->FindExisting(one.guest_address, [&](const Native::ImageEntry& entry) {
                const auto& c = entry.info;
                return !entry.from_cpu && entry.image && !entry.reused.load(std::memory_order_relaxed) &&
                       c.resources.layers == 2 && c.resources.levels == 1 && !c.props.is_depth && c.num_samples == 1 &&
                       c.pixel_format == one.pixel_format && c.pitch == one.pitch && c.tile_mode == one.tile_mode &&
                       c.size.width >= one.size.width && c.size.height >= one.size.height;
            })) {
            both->last_use.store(frame, std::memory_order_relaxed);
            dst = both;
        }
    }
#ifdef RYGT_VR_DEV
    if (RytyVr::InStereo()) { // DIAG-GT7-822: each kind of resolve in a race once, and what lies at its result's address
        static std::mutex told_mutex;
        static std::set<std::array<u64, 4>> told;
        const std::array<u64, 4> kind{src->info.guest_address, dst->info.guest_address,
            u64(src_desc.view_info.range.base.layer) << 32 | dst_desc.view_info.range.base.layer,
            u64(src->info.resources.layers) << 32 | dst->info.resources.layers};
        std::scoped_lock told_lock{told_mutex};
        if (told.size() < 60 && told.insert(kind).second) {
            const auto tell = [](const char* what, const Native::ImageEntry& entry) {
                const auto& i = entry.info;
                std::fprintf(stderr, "[vr] DIAG-GT7-822   %s %llx %ux%u samples %u layers %u pitch %u tiles %u %s, written %llu, reused %u, cpu %u, used %u\n", what,
                             (unsigned long long)i.guest_address, i.size.width, i.size.height, i.num_samples, i.resources.layers, i.pitch, u32(i.tile_mode),
                             vk::to_string(i.pixel_format).c_str(), (unsigned long long)entry.write_version.load(), u32(entry.reused.load()), u32(entry.from_cpu),
                             u32(entry.last_use.load()));
            };
            std::fprintf(stderr, "[vr] DIAG-GT7-822 resolve, frame %u: layer %u to %u, extents %u and %u, names %ux%u and %ux%u\n", u32(frame),
                         src_desc.view_info.range.base.layer, dst_desc.view_info.range.base.layer, src_desc.view_info.range.extent.layers,
                         dst_desc.view_info.range.extent.layers, src_desc.info.size.width, src_desc.info.size.height, dst_desc.info.size.width, dst_desc.info.size.height);
            tell("from", *src), tell("to", *dst);
            registry->FindExisting(dst->info.guest_address, [&](const Native::ImageEntry& entry) { tell("there", entry); return false; });
        }
    }
#endif
    // GT7-UW: a resolve of a picture drawn with depth this frame (a race's minimaps are drawn
    // with MSAA and resolved before the HUD shows them) passes that on to its result.
    if (HudSplitOn()) {
        const auto it = hud_depth_drawn.find(src->info.guest_address);
        if (it != hud_depth_drawn.end() && it->second == frame) {
            hud_depth_drawn[dst->info.guest_address] = frame;
        }
    }
    Stream& s = Begin();
    // NAT-122: a fill before the resolve is applied before it (left pending, it cleared the
    // resolved picture at its first read: GT Sport's minimaps, resolved into the scratch pool).
    ApplyRewrite(*src);
    ApplyRewrite(*dst);
    registry->ForgetFillHistory(dst->info.guest_address, dst->info.guest_size, dst);
    if (r.FrameDumpActive()) {
        r.FrameDumpEvent(fmt::format("resolve {:#x} {}x{} x{} -> {:#x} {}x{} x{}",
                                     src->info.guest_address, src->info.size.width,
                                     src->info.size.height, src->info.num_samples,
                                     dst->info.guest_address, dst->info.size.width,
                                     dst->info.size.height, dst->info.num_samples));
        if (r.FrameDumpCollecting() &&
            std::ranges::find(dump_entries, dst) == dump_entries.end()) {
            dump_entries.push_back(dst);
        }
    }
    PrepareImages();
    GlobalBarrier();
    const auto layers = std::min(src_desc.view_info.range.extent.layers,
                                 dst_desc.view_info.range.extent.layers);
    const vk::ImageResolve region{
        .srcSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor,
                        .mipLevel = 0,
                        .baseArrayLayer = src_desc.view_info.range.base.layer,
                        .layerCount = layers},
        .dstSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor,
                        .mipLevel = 0,
                        .baseArrayLayer = dst_desc.view_info.range.base.layer,
                        .layerCount = layers},
        // FIX-154: the targets the resolve names (they may share larger pictures).
        .extent{std::min({src->info.size.width, dst->info.size.width, src_desc.info.size.width,
                          dst_desc.info.size.width}),
                std::min({src->info.size.height, dst->info.size.height,
                          src_desc.info.size.height, dst_desc.info.size.height}),
                1},
    };
    const vk::Image src_image{Handle<VkImage_T>(src->image->NativeHandle())};
    const vk::Image dst_image{Handle<VkImage_T>(dst->image->NativeHandle())};
    // FIX-GT7-044: the scratch pool's targets keep the format they were made with, whatever is drawn
    // into them later (NAT-113). vkCmdResolveImage wants one format on both sides: GT7's menu course
    // map, drawn in R8G8B8A8, came out converted to 10-bit fields once a 512x512 A2B10G10R10 target
    // was left at 0x100a0b0000 (the rewards screen draws one), and the map's texture read those bits
    // as R8G8B8A8: an orange line and a rainbow shadow instead of white and grey. A view of the
    // source's format writes the bits a guest resolve would. SHADGT_NATIVE_RESOLVE_VIEW=0: as before.
    static const bool resolve_view = [] {
        const char* env = std::getenv("SHADGT_NATIVE_RESOLVE_VIEW");
        return !(env && env[0] == '0');
    }();
    const auto src_format = src->image->Desc().format;
    if (resolve_view && layers == 1 && src->image->Desc().samples > 1 &&
        dst->image->Desc().samples == 1 && src_format != dst->image->Desc().format &&
        src->info.num_bits == dst->info.num_bits) {
        static std::atomic<u32> logged{};
        if (const u32 n = logged++; n < 8) {
            LOG_WARNING(Render_Vulkan,
                        "FIX-GT7-044: resolve {:#x} {} into {:#x}, a {} target, the guest's {}",
                        src->info.guest_address, vk::to_string(src->info.pixel_format),
                        dst->info.guest_address, vk::to_string(dst->info.pixel_format),
                        vk::to_string(dst_desc.info.pixel_format));
        }
        // Views made for attachments: ImageEntry::View's are for sampling or storage only. The mode
        // follows the views' format, which can differ from the one the guest names.
        const vk::Format view_format = static_cast<vk::Format>(src_format);
        const auto attachment_view = [&](const Native::ImageEntry& entry, u32 layer) {
            VideoCore::ImageViewInfo view_info{};
            view_info.format = view_format;
            view_info.range.base.layer = u16(layer);
            return View(entry, view_info, ViewUse::Attachment);
        };
        const vk::ImageView src_view = attachment_view(*src, region.srcSubresource.baseArrayLayer);
        const vk::ImageView dst_view = attachment_view(*dst, region.dstSubresource.baseArrayLayer);
        if (src_view && dst_view) {
            const std::string_view numeric = vk::componentNumericFormat(view_format, 0);
            const vk::RenderingAttachmentInfo attachment{
                .imageView = src_view,
                .imageLayout = vk::ImageLayout::eGeneral,
                .resolveMode = numeric == "UINT" || numeric == "SINT"
                                   ? vk::ResolveModeFlagBits::eSampleZero
                                   : vk::ResolveModeFlagBits::eAverage,
                .resolveImageView = dst_view,
                .resolveImageLayout = vk::ImageLayout::eGeneral,
                .loadOp = vk::AttachmentLoadOp::eLoad,
                .storeOp = vk::AttachmentStoreOp::eStore,
            };
            s.cmd.beginRendering(vk::RenderingInfo{
                .renderArea{.extent = {region.extent.width, region.extent.height}},
                .layerCount = 1,
                .colorAttachmentCount = 1,
                .pColorAttachments = &attachment,
            });
            s.cmd.endRendering();
            Written(dst);
            s.buffers_written = true;
            ++s.commands;
            return;
        }
    }
    if (src->image->Desc().samples > 1 && dst->image->Desc().samples == 1) {
        const auto src_format = src->image->Desc().format;
        if (src_format != dst->image->Desc().format) {
            // Resolve through attachment views in the source format. Vulkan's
            // direct resolve requires identical image formats.
            static const bool resolve_view = [] {
                const char* env = std::getenv("SHADGT_NATIVE_RESOLVE_VIEW");
                return !(env && env[0] == '0');
            }();
            const vk::Format format = static_cast<vk::Format>(src_format);
            const vk::Format dst_format = static_cast<vk::Format>(dst->image->Desc().format);
            const bool view_compatible = [&] {
                try { return VideoCore::IsVulkanFormatCompatible(dst_format, format); }
                catch (const std::out_of_range&) { return false; }
            }();
            const bool compatible = resolve_view && layers == 1 &&
                src->info.num_bits == dst->info.num_bits &&
                view_compatible &&
                r.instance.GetSupportedFormat(format, vk::FormatFeatureFlags2{src->backend_features}) == format &&
                r.instance.GetSupportedFormat(format, vk::FormatFeatureFlags2{dst->backend_features}) == format;
            const auto attachment_view = [&](const Native::ImageEntry& entry, u32 layer) {
                VideoCore::ImageViewInfo view{};
                view.format = format;
                view.range.base.layer = u16(layer);
                return View(entry, view, ViewUse::Attachment);
            };
            const auto src_view = compatible ? attachment_view(*src, region.srcSubresource.baseArrayLayer) : vk::ImageView{};
            const auto dst_view = compatible ? attachment_view(*dst, region.dstSubresource.baseArrayLayer) : vk::ImageView{};
            if (src_view && dst_view) {
                const std::string_view numeric = vk::componentNumericFormat(format, 0);
                const vk::RenderingAttachmentInfo attachment{
                .imageView = src_view,
                .imageLayout = vk::ImageLayout::eGeneral,
                .resolveMode = numeric == "UINT" || numeric == "SINT"
                                   ? vk::ResolveModeFlagBits::eSampleZero
                                   : vk::ResolveModeFlagBits::eAverage,
                .resolveImageView = dst_view,
                .resolveImageLayout = vk::ImageLayout::eGeneral,
                .loadOp = vk::AttachmentLoadOp::eLoad,
                .storeOp = vk::AttachmentStoreOp::eStore,
                };
                s.cmd.beginRendering(vk::RenderingInfo{
                    .renderArea{.extent = {region.extent.width, region.extent.height}},
                    .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &attachment});
                s.cmd.endRendering();
                Written(dst);
                s.buffers_written = true;
                ++s.commands;
                return;
            }
            // A same-format single-sample intermediate can be copied bitwise
            // to a size-compatible destination without requiring mutable views.
            if (src->info.num_bits != dst->info.num_bits ||
                vk::blockSize(format) != vk::blockSize(dst_format) ||
                src->info.props.is_block || dst->info.props.is_block)
                UNREACHABLE_MSG("Resolve requires size-compatible uncompressed color formats");
            auto scratch = device->CreateImage({.format = src_format,
                .width = region.extent.width, .height = region.extent.height,
                .layers = layers, .samples = 1,
                .usage = Native::Rhi::ImageUsageTransferSrc | Native::Rhi::ImageUsageTransferDst,
                .name = "resolve format intermediate"});
            if (!scratch) UNREACHABLE_MSG("Unable to allocate resolve format intermediate");
            device->RecordPendingImageInit(*s.list);
            auto middle = region;
            middle.dstSubresource.baseArrayLayer = 0;
            const vk::Image temporary{Handle<VkImage_T>(scratch->NativeHandle())};
            s.cmd.resolveImage(src_image, vk::ImageLayout::eGeneral, temporary,
                               vk::ImageLayout::eGeneral, middle);
            s.list->Barrier(Native::Rhi::ScopeTransfer, Native::Rhi::ScopeTransfer);
            vk::ImageCopy copy{.srcSubresource = middle.dstSubresource,
                               .dstSubresource = region.dstSubresource, .extent = region.extent};
            s.cmd.copyImage(temporary, vk::ImageLayout::eGeneral, dst_image,
                            vk::ImageLayout::eGeneral, copy);
            // RHI image destruction is deferred by the scheduler timeline.
            scratch.reset();
            Written(dst);
            s.buffers_written = true;
            ++s.commands;
            return;
        }
        CmdBuf{s.cmd}.resolveImage(src_image, vk::ImageLayout::eGeneral, dst_image,
                                   vk::ImageLayout::eGeneral, region);
    } else {
        const vk::ImageCopy copy{
            .srcSubresource = region.srcSubresource,
            .dstSubresource = region.dstSubresource,
            .extent = region.extent,
        };
        CmdBuf{s.cmd}.copyImage(src_image, vk::ImageLayout::eGeneral, dst_image,
                                vk::ImageLayout::eGeneral, copy);
    }
    Written(dst);
    s.buffers_written = true;
    ++s.commands;
}

} // namespace Vulkan
