// REFACTOR-SGT-308: NativeRenderer's images, views and samplers, moved from vk_rasterizer_native.cpp.
#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"

namespace Vulkan {

namespace {


// The texture cache's image usage, features and type (texture_cache/image.cpp), so native
// images are made as its images are.
vk::ImageUsageFlags UsageOf(const Instance& instance, const VideoCore::ImageInfo& info) {
    vk::ImageUsageFlags usage = vk::ImageUsageFlagBits::eTransferSrc |
                                vk::ImageUsageFlagBits::eTransferDst |
                                vk::ImageUsageFlagBits::eSampled;
    if (!info.props.is_block) {
        if (instance.IsAttachmentFeedbackLoopLayoutSupported()) {
            usage |= vk::ImageUsageFlagBits::eAttachmentFeedbackLoopEXT;
        }
        if (info.props.is_depth) {
            usage |= vk::ImageUsageFlagBits::eDepthStencilAttachment;
        } else {
            usage |= vk::ImageUsageFlagBits::eColorAttachment;
            if (info.num_samples == 1 || instance.IsMultisampleStorageImageSupported()) {
                usage |= vk::ImageUsageFlagBits::eStorage;
            }
        }
    } else {
        usage |= vk::ImageUsageFlagBits::eStorage;
    }
    return usage;
}

vk::FormatFeatureFlags2 FeaturesOf(vk::ImageUsageFlags usage) {
    vk::FormatFeatureFlags2 features{};
    if (usage & vk::ImageUsageFlagBits::eTransferSrc) {
        features |= vk::FormatFeatureFlagBits2::eTransferSrc;
    }
    if (usage & vk::ImageUsageFlagBits::eTransferDst) {
        features |= vk::FormatFeatureFlagBits2::eTransferDst;
    }
    if (usage & vk::ImageUsageFlagBits::eSampled) {
        features |= vk::FormatFeatureFlagBits2::eSampledImage;
    }
    if (usage & vk::ImageUsageFlagBits::eColorAttachment) {
        features |= vk::FormatFeatureFlagBits2::eColorAttachment;
    }
    if (usage & vk::ImageUsageFlagBits::eDepthStencilAttachment) {
        features |= vk::FormatFeatureFlagBits2::eDepthStencilAttachment;
    }
    return features;
}

vk::ImageType TypeOf(AmdGpu::ImageType type) {
    return type == AmdGpu::ImageType::Color3D ? vk::ImageType::e3D : vk::ImageType::e2D;
}

u32 RhiUsage(vk::ImageUsageFlags usage) {
    u32 result = 0;
    if (usage & vk::ImageUsageFlagBits::eSampled) {
        result |= Native::Rhi::ImageUsageSampled;
    }
    if (usage & vk::ImageUsageFlagBits::eStorage) {
        result |= Native::Rhi::ImageUsageStorage;
    }
    if (usage & vk::ImageUsageFlagBits::eColorAttachment) {
        result |= Native::Rhi::ImageUsageColorTarget;
    }
    if (usage & vk::ImageUsageFlagBits::eDepthStencilAttachment) {
        result |= Native::Rhi::ImageUsageDepthTarget;
    }
    if (usage & vk::ImageUsageFlagBits::eTransferSrc) {
        result |= Native::Rhi::ImageUsageTransferSrc;
    }
    if (usage & vk::ImageUsageFlagBits::eTransferDst) {
        result |= Native::Rhi::ImageUsageTransferDst;
    }
    return result | Native::Rhi::ImageUsageMutableFormat;
}
} // namespace


// Port of xacidr4inx's reflection fix (RyGT 0066): square colour images of six layers or more can
// be viewed as cube arrays. Not depth images (GT7's shadow cascades). FIX-GT7-084: what View checks
// before it makes a cube-array view.
static bool CubeCompatible(const Instance& instance, u32 width, u32 height, u32 layers, u32 samples,
                           bool volume, bool depth) {
    return instance.IsImageCubeArraySupported() && !volume && !depth && width == height &&
           layers >= 6 && samples == 1;
}

Native::MadeImage NativeRenderer::MakeImage(const VideoCore::ImageInfo& info, bool render_target) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::MakeImage}; // DIAG-SGT-023
    constexpr u64 GuestLimit = u64{1} << 40;
    if (FaultAheadEnabled() && info.guest_size && info.guest_address < GuestLimit &&
        info.guest_size <= GuestLimit - info.guest_address) {
        const auto begin = VideoCore::PageManager::GetPageAddr(info.guest_address);
        const auto end = VideoCore::PageManager::GetNextPageAddr(info.guest_address + info.guest_size - 1);
        page_watches.ExcludeAndTrack(begin, end, [&](VAddr page, u64 size) {
            r.page_manager.UpdatePageWatchers(page, size, VideoCore::PageOp::Track);
        });
    }
    Native::MadeImage made{};
    if (info.pixel_format == vk::Format::eUndefined) {
        return made;
    }
    const Instance& instance = r.instance;
    vk::ImageCreateFlags flags{vk::ImageCreateFlagBits::eMutableFormat |
                               vk::ImageCreateFlagBits::eExtendedUsage};
    if (CubeCompatible(instance, info.size.width, info.size.height, info.resources.layers,
                       info.num_samples, info.props.is_volume, info.props.is_depth)) {
        flags |= vk::ImageCreateFlagBits::eCubeCompatible;
    }
    if (info.props.is_volume) {
        flags |= vk::ImageCreateFlagBits::e2DArrayCompatible;
        if (instance.Is2dViewOf3dSupported()) {
            flags |= vk::ImageCreateFlagBits::e2DViewCompatibleEXT;
        }
    }
    if (info.props.is_block && instance.IsBlockTexelViewSupported()) {
        flags |= vk::ImageCreateFlagBits::eBlockTexelViewCompatible;
    }
    vk::ImageUsageFlags usage = UsageOf(instance, info);
    vk::FormatFeatureFlags2 features = FeaturesOf(usage);
    vk::Format format = instance.GetSupportedFormat(info.pixel_format, features);
    const vk::ImageType type = TypeOf(info.type);
    if (info.props.is_depth) {
        // NEO-GTS-508: depth attachments of pipelines with the game's sample positions.
        flags |= instance.SampleLocationsDepthFlag(format, type, usage, flags);
    }
    auto properties =
        instance.GetPhysicalDevice().getImageFormatProperties2(vk::PhysicalDeviceImageFormatInfo2{
            .format = format,
            .type = type,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = usage,
            .flags = flags,
        });
    // FIX-232: an AMD driver refused BC6H images with storage use (about two million lookups
    // of a tester's session found no image: textures missing). Such an image is made without
    // the storage use (and the block-texel-view flag that goes with it): it is still sampled
    // and copied as the game does with it. SHADGT_BLOCK_NO_STORAGE_FALLBACK=1 keeps the old way.
    static const bool fallback = [] {
        const char* env = std::getenv("SHADGT_BLOCK_NO_STORAGE_FALLBACK");
        return !(env && env[0] == '1');
    }();
    if (properties.result != vk::Result::eSuccess && fallback &&
        (usage & vk::ImageUsageFlagBits::eStorage)) {
        const vk::ImageUsageFlags reduced = usage & ~vk::ImageUsageFlagBits::eStorage;
        const vk::ImageCreateFlags reduced_flags =
            flags & ~vk::ImageCreateFlagBits::eBlockTexelViewCompatible;
        const vk::Format reduced_format =
            instance.GetSupportedFormat(info.pixel_format, FeaturesOf(reduced));
        auto retry = instance.GetPhysicalDevice().getImageFormatProperties2(
            vk::PhysicalDeviceImageFormatInfo2{
                .format = reduced_format,
                .type = type,
                .tiling = vk::ImageTiling::eOptimal,
                .usage = reduced,
                .flags = reduced_flags,
            });
        if (retry.result == vk::Result::eSuccess) {
            static std::atomic<u32> logged{};
            if (Sample(logged)) {
                LOG_WARNING(Render_Vulkan,
                            "FIX-232: format {} ({}x{}) made without storage use (the driver "
                            "refuses it with storage)",
                            vk::to_string(format), info.size.width, info.size.height);
            }
            usage = reduced;
            flags = reduced_flags;
            format = reduced_format;
            features = FeaturesOf(reduced);
            properties = retry;
        }
    }
    if (properties.result != vk::Result::eSuccess) {
        static std::atomic<u32> logged{};
        if (Sample(logged)) {
            LOG_ERROR(Render_Vulkan, "NAT-100: no image of format {} ({}x{}) at {:#x}: {}, usage={}, flags={}",
                      vk::to_string(format), info.size.width, info.size.height,
                      info.guest_address, vk::to_string(properties.result),
                      vk::to_string(usage), vk::to_string(flags));
        }
        return made;
    }
    const vk::ImageCreateInfo image_ci{
        .flags = flags,
        .imageType = type,
        .format = format,
        .extent{info.size.width, info.size.height, std::max(info.size.depth, 1u)},
        .mipLevels = std::max<u32>(info.resources.levels, 1),
        .arrayLayers = type == vk::ImageType::e3D ? 1u : std::max<u32>(info.resources.layers, 1),
        .samples = LiverpoolToVK::NumSamples(
            info.num_samples, properties.value.imageFormatProperties.sampleCounts),
        .tiling = vk::ImageTiling::eOptimal,
        .usage = usage,
        .initialLayout = vk::ImageLayout::eUndefined,
    };
    u64 recycle_key = 0;
    if (RecycleFrameTextures() && !render_target && info.guest_size != 0 &&
        info.guest_size <= 1_MB && ListedInPlace(info.guest_address, info.guest_size)) {
        const std::array<u64, 8> shape{
            u64(static_cast<VkImageCreateFlags>(flags)),
            u64(type) | u64(format) << 32,
            u64(image_ci.extent.width) | u64(image_ci.extent.height) << 32,
            u64(image_ci.extent.depth) | u64(image_ci.mipLevels) << 32,
            u64(image_ci.arrayLayers) | u64(image_ci.samples) << 32,
            u64(static_cast<VkImageUsageFlags>(usage)),
            u64(static_cast<VkFormatFeatureFlags2>(features)),
            u64(info.props.is_depth) | u64(info.props.has_stencil) << 1 |
                u64(info.props.is_volume) << 2 | u64(info.pixel_format) << 32,
        };
        recycle_key = XXH3_64bits(shape.data(), sizeof(shape)) | 1;
        std::scoped_lock lock{recycle_mutex};
        Native::LockTime::LeafHold leaf_hold_214{Native::LockTime::LeafRecycle}; // FEAT-SGT-079 (free26)
        // FEAT-SGT-079 (free9): not reused while a job begun before its texture went may still bind
        // it (a draw without `mutex` holding the old entry): a new image is made instead (counted).
        const auto settled = [&](RecycledImage& free) {
            if (free.flight != 0 && !AmdGpu::DrawPipe::FlightClear(free.flight)) {
                ++recycle_held;
                return false;
            }
            // FEAT-SGT-079 (free25d): and only once every list that may still use it has run and its submit is
            // done: the mark is taken once the flight cleared (a job in flight could still begin a list).
            if (life_marks.on.load(std::memory_order_relaxed)) {
                if (free.life == 0) free.life = ListMark(r.scheduler.CurrentTick());
                if (!MarkFree(free.life, r.scheduler.GetWorkSemaphore()->KnownGpuTick())) {
                    recycle_cooling.fetch_add(1, std::memory_order_relaxed);
                    return false;
                }
            }
            return true;
        };
        // FEAT-SGT-079 (free25d): with lifetime marks, the first settled one (its marks are taken ahead, each
        // frame: CoolRecyclePool); without, the front only, as before.
        if (const auto found = recycle_pool.find(recycle_key); found != recycle_pool.end() && !found->second.empty()) {
            auto& pool = found->second;
            // FEAT-SGT-079 (free25e): a pooled image is given only when its own description is the shape asked
            // for. One that is not (pooled under a key its handle inherited from an earlier image) is dropped
            // and counted (must be 0): given out, a copy of this shape's mips would write past its end.
            const auto wanted_format = Native::Rhi::FormatFromVk(static_cast<u32>(format));
            std::erase_if(pool, [&](RecycledImage& free) {
                if (!free.image) return true;
                const auto& d = free.image->Desc();
                if (d.width == image_ci.extent.width && d.height == image_ci.extent.height &&
                    d.depth == image_ci.extent.depth && d.mips == image_ci.mipLevels &&
                    d.layers == image_ci.arrayLayers && d.format == wanted_format) {
                    return false;
                }
                static std::atomic<u32> logged{};
                if (logged.fetch_add(1, std::memory_order_relaxed) < 8) {
                    LOG_ERROR(Render_Vulkan, "FEAT-SGT-079 free25e: pooled image {:#x} is {}x{}x{} mips {} layers {} "
                              "format {}, its pool's shape {}x{}x{} mips {} layers {} format {} (for {:#x}): dropped",
                              free.image->NativeHandle(), d.width, d.height, d.depth, d.mips, d.layers, u32(d.format),
                              image_ci.extent.width, image_ci.extent.height, image_ci.extent.depth,
                              image_ci.mipLevels, image_ci.arrayLayers, u32(wanted_format), info.guest_address);
                }
                recycle_wrong_shape.fetch_add(1, std::memory_order_relaxed);
                const u64 handle = free.image->NativeHandle();
                recycle_keys.erase(handle);
                // Kept for the run, never given out (no list may still use it; destroyed at teardown).
                if (const auto kept = recycle_views.find(handle); kept != recycle_views.end()) {
                    for (auto& record : kept->second) free.records.push_back(std::move(record));
                    recycle_views.erase(kept);
                }
                recycle_quarantine.push_back(std::move(free));
                --recycle_free;
                return true;
            });
            auto it = pool.begin();
            if (life_marks.on.load(std::memory_order_relaxed)) {
                while (it != pool.end() && !settled(*it)) ++it;
            } else if (!settled(*it)) {
                it = pool.end();
            }
            if (it != pool.end()) {
                auto& free = *it;
                made.image = std::move(free.image);
                made.usage = free.usage;
                made.features = free.features;
                if (!free.records.empty()) {
                    recycle_views[made.image->NativeHandle()] = std::move(free.records);
                }
                pool.erase(it);
                --recycle_free;
                ++recycle_taken;
                return made;
            }
        }
    }
    Native::Rhi::ImageDesc desc{};
    desc.dim = type == vk::ImageType::e3D ? Native::Rhi::ImageDim::D3 : Native::Rhi::ImageDim::D2;
    desc.format = Native::Rhi::FormatFromVk(static_cast<u32>(format));
    desc.width = image_ci.extent.width;
    desc.height = image_ci.extent.height;
    desc.depth = image_ci.extent.depth;
    desc.mips = image_ci.mipLevels;
    desc.layers = image_ci.arrayLayers;
    desc.samples = static_cast<u32>(image_ci.samples);
    desc.usage = RhiUsage(usage);
    made.image = Native::Rhi::CreateVulkanImage(
        *device, static_cast<const VkImageCreateInfo&>(image_ci), desc);
    made.usage = static_cast<u32>(static_cast<VkImageUsageFlags>(usage));
    made.features = static_cast<u64>(static_cast<VkFormatFeatureFlags2>(features));
    if (recycle_key != 0 && made.image) {
        std::scoped_lock lock{recycle_mutex};
        Native::LockTime::LeafHold leaf_hold_252{Native::LockTime::LeafRecycle}; // FEAT-SGT-079 (free26)
        recycle_keys[made.image->NativeHandle()] = recycle_key;
        ++recycle_made;
        if (const auto kept = recycle_views.find(made.image->NativeHandle()); kept != recycle_views.end()) {
            RecycledImage views_only{}; // free25e: an earlier image's views under this new handle
            views_only.records = std::move(kept->second);
            recycle_quarantine.push_back(std::move(views_only));
            recycle_views.erase(kept);
            recycle_stale_keys.fetch_add(1, std::memory_order_relaxed);
        }
    } else if (made.image && RecycleFrameTextures()) {
        // FEAT-SGT-079 (free25e): a new image of no pooled shape whose handle an earlier image had: that one's
        // books go (whatever path let it go without them), so this one is never pooled under its shape.
        std::scoped_lock lock{recycle_mutex};
        Native::LockTime::LeafHold leaf_hold_e1{Native::LockTime::LeafRecycle}; // FEAT-SGT-079 (free26)
        const u64 handle = made.image->NativeHandle();
        if (recycle_keys.erase(handle) != 0) recycle_stale_keys.fetch_add(1, std::memory_order_relaxed);
        if (const auto kept = recycle_views.find(handle); kept != recycle_views.end()) {
            RecycledImage views_only{}; // the earlier image's views (kept for the run; counted by size)
            views_only.records = std::move(kept->second);
            recycle_quarantine.push_back(std::move(views_only));
            recycle_views.erase(kept);
        }
    }
    return made;
}

// FEAT-SGT-079 (free25e): an image MakeImage made (or took from the pool) for a texture another thread had made
// meanwhile, given back by the registry. One of a pooled shape goes (back) to the pool with its views: never bound
// (no entry held it), so free at once. Any other loses its pool books before it goes: its handle may come back for
// another image, which would otherwise be pooled under this one's shape and given to a texture of that shape (the
// copies of its mips written past the image's end: the free25b and free25d device faults).
void NativeRenderer::UnusedMadeImage(std::unique_ptr<Native::Rhi::Image>& image, u32 usage, u64 features) {
    if (!image) return;
    std::scoped_lock lock{recycle_mutex};
    Native::LockTime::LeafHold leaf_hold_e2{Native::LockTime::LeafRecycle}; // FEAT-SGT-079 (free26)
    const u64 handle = image->NativeHandle();
    std::vector<ViewRecord> records;
    if (const auto kept = recycle_views.find(handle); kept != recycle_views.end()) {
        records = std::move(kept->second);
        recycle_views.erase(kept);
    }
    const auto key = recycle_keys.find(handle);
    if (key != recycle_keys.end() && RecycleFrameTextures() && recycle_free < 96) {
        RecycledImage free{std::move(image), std::move(records), usage, features};
        recycle_pool[key->second].push_back(std::move(free));
        ++recycle_free;
        recycle_returned.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (key != recycle_keys.end()) {
        recycle_keys.erase(key);
        recycle_forgotten.fetch_add(1, std::memory_order_relaxed);
    }
    if (!records.empty()) { // views of an image that goes now (kept for the run; counted by size)
        RecycledImage views_only{};
        views_only.records = std::move(records);
        recycle_quarantine.push_back(std::move(views_only));
    }
}

// DIAG-SGT-019 (SHADGT_DIAG_DESCRIPTOR_REUSE=1): what a view shows, for the report of the
// descriptor sets that were not found. Called with views_mutex held.
template <class Stats>
static void DiagNameView(Stats& stats, const Native::ImageEntry& entry, vk::ImageView view) {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_DIAG_DESCRIPTOR_REUSE");
        return env && env[0] == '1';
    }();
    if (!on) return;
    const VAddr at = entry.info.guest_address;
    stats.miss_diag_view_names[u64(static_cast<VkImageView>(view))] = fmt::format(
        "{} {}x{} {} mips {} layers {} at {:#x}xxxxxx",
        !entry.from_cpu ? "target" : "texture", entry.info.size.width, entry.info.size.height,
        vk::to_string(entry.info.pixel_format), entry.info.resources.levels,
        entry.info.resources.layers, at >> 24);
}

bool NativeRenderer::HasView(const Native::ImageEntry& entry, const VideoCore::ImageViewInfo& requested,
                             ViewUse use) {
    std::scoped_lock lock{views_mutex};
    Native::LockTime::LeafHold leaf_hold_278{Native::LockTime::LeafViews}; // FEAT-SGT-079 (free26)
    const auto found = views.find(&entry);
    if (found == views.end()) return false;
    return std::ranges::any_of(found->second, [&](const auto& record) {
        return record.use == use && record.info == requested;
    });
}

vk::ImageView NativeRenderer::View(const Native::ImageEntry& entry,
                                   const VideoCore::ImageViewInfo& requested, ViewUse use) {
    std::unique_lock lock{views_mutex}; // free25b: let go to take `mutex` (below)
    Native::LockTime::LeafHold leaf_hold_288{Native::LockTime::LeafViews}; // FEAT-SGT-079 (free26)
    auto trace_view=[&](vk::ImageView handle,bool cached){
        if(!SceneTrace::Id())return;
        const auto& d=entry.image->Desc();const u32 mips=std::max(d.mips,1u),layers=d.dim==Native::Rhi::ImageDim::D3?1u:std::max(d.layers,1u);
        const u32 first=std::min<u32>(requested.range.base.level,mips-1),count=std::clamp<u32>(requested.range.extent.levels,1,mips-first);
        const u32 layer=std::min<u32>(requested.range.base.layer,layers-1),layer_count=std::clamp<u32>(requested.range.extent.layers,1,layers-layer);
        const float min_lod=requested.min_lod && r.instance.IsImageViewMinLodSupported()?std::min(float(requested.min_lod)/256.f,float(first+count-1)):0.f;
        r.FrameDumpEvent(fmt::format("scene-view id={} address={:#x} handle={:#x} use={} cached={} normalized_mip={}+{} normalized_layer={}+{} effective_min_lod={} min_lod_supported={} image_format={} requested_format={}",SceneTrace::Id(),entry.info.guest_address,reinterpret_cast<u64>(static_cast<VkImageView>(handle)),u32(use),cached,first,count,layer,layer_count,min_lod,r.instance.IsImageViewMinLodSupported(),u32(d.format),u32(requested.format)));
    };
    // FEAT-SGT-079 (free25b): a draw without `mutex` that must make a view takes `mutex` with views_mutex let
    // go, then looks again. free25 took it here holding views_mutex (OrdView is a hard bit): the other recorder,
    // holding `mutex`, then waited for views_mutex, and both stopped (the free25 lock-up: a draw waiting for
    // `mutex` at ordered bit 4, the other holding it). Elsewhere (no draw without `mutex`): as before.
    for (bool again = true;; again = false) {
    auto& records = views[&entry];
    if (records.empty() && entry.image && RecycleFrameTextures()) {
        // PERF-SGT-021: an image from the pool comes with its views
        std::scoped_lock recycle_lock{recycle_mutex};
        Native::LockTime::LeafHold leaf_hold_305{Native::LockTime::LeafRecycle}; // FEAT-SGT-079 (free26)
        const u64 image_handle = entry.image->NativeHandle();
        if (recycle_keys.contains(image_handle)) {
            if (const auto kept = recycle_views.find(image_handle); kept != recycle_views.end()) {
                records = std::move(kept->second);
                recycle_views.erase(kept);
                for (const auto& record : records) DiagNameView(stats, entry, *record.view);
            }
            if (std::ranges::find(recycle_live, &entry) == recycle_live.end()) {
                recycle_live.push_back(&entry);
            }
        }
    }
    for (const auto& record : records) {
        if (record.use == use && record.info == requested) {
            trace_view(*record.view,true);
            return *record.view;
        }
    }
    if (again && Native::LockTime::FreeLock::Unlocked()) {
        lock.unlock();
        leaf_hold_288.Leave(); // FEAT-SGT-079 (free26)
        Native::LockTime::NoteOrdered(Native::LockTime::OrdView); // takes `mutex` (no other lock held here)
        lock.lock();
        leaf_hold_288.Enter();
        continue;
    }
    break;
    }
    auto& records = views[&entry];
    Native::LockTime::NoteOrdered(Native::LockTime::OrdView); // FEAT-SGT-079 (ordered1)
    // As the texture cache's ImageView (texture_cache/image_view.cpp), on the native image.
    const auto& image_desc = entry.image->Desc();
    const vk::Image image{Handle<VkImage_T>(entry.image->NativeHandle())};
    const vk::Format image_format = static_cast<vk::Format>(image_desc.format);
    const bool volume = image_desc.dim == Native::Rhi::ImageDim::D3;
    VideoCore::ImageViewInfo info = requested;
    // A view never reaches past the image (a T# may name more levels or layers than the
    // layout the image was made for).
    const u32 mips = std::max<u32>(image_desc.mips, 1);
    const u32 layers = volume ? 1u : std::max<u32>(image_desc.layers, 1);
    info.range.base.level = std::min<u32>(info.range.base.level, mips - 1);
    info.range.extent.levels =
        std::clamp<u32>(info.range.extent.levels, 1, mips - info.range.base.level);
    info.range.base.layer = std::min<u32>(info.range.base.layer, layers - 1);
    info.range.extent.layers =
        std::clamp<u32>(info.range.extent.layers, 1, layers - info.range.base.layer);

    vk::ImageUsageFlags usage{entry.backend_usage};
    if (use != ViewUse::Storage) {
        usage &= ~vk::ImageUsageFlagBits::eStorage;
    }
    vk::ImageViewUsageCreateInfo usage_ci{.usage = usage};
    vk::ImageViewMinLodCreateInfoEXT min_lod_ci{};
    if (info.min_lod != 0 && r.instance.IsImageViewMinLodSupported()) {
        const float last_level =
            static_cast<float>(info.range.base.level + info.range.extent.levels - 1);
        min_lod_ci.minLod = std::min(static_cast<float>(info.min_lod) / 256.f, last_level);
        usage_ci.pNext = &min_lod_ci;
    }
    vk::Format format = info.format;
    vk::ImageAspectFlags aspect = vk::ImageAspectFlagBits::eColor;
    if (entry.info.props.is_depth) {
        // A depth image: attachments see depth (and stencil); a T# names R32/R16 for depth and
        // R8 for stencil.
        const vk::ImageAspectFlags all =
            entry.info.props.has_stencil
                ? vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil
                : vk::ImageAspectFlagBits::eDepth;
        if (use == ViewUse::Attachment) {
            aspect = all;
        } else if (entry.info.props.has_stencil && !LiverpoolToVK::IsFormatDepthCompatible(format) &&
                   LiverpoolToVK::IsFormatStencilCompatible(format)) {
            aspect = vk::ImageAspectFlagBits::eStencil;
        } else {
            aspect = vk::ImageAspectFlagBits::eDepth;
        }
        format = image_format;
    } else {
        format = r.instance.GetSupportedFormat(format, vk::FormatFeatureFlags2{entry.backend_features});
    }
    vk::ImageViewType view_type = VideoCore::ConvertImageViewType(info.type);
    if (use == ViewUse::CubeSampled) {
        // FIX-GT7-084: whole cubes of a picture made cube compatible (CubeCompatible: not depth),
        // else the slot is bound empty.
        const auto whole_layers = Native::CubeViewLayers(r.instance.IsImageCubeArraySupported(),
            volume, image_desc.width, image_desc.height,
            image_desc.layers, image_desc.samples, info.range.extent.layers);
        if (!whole_layers || entry.info.props.is_depth) return {};
        info.range.extent.layers = whole_layers;
        view_type = vk::ImageViewType::eCubeArray;
    }
    if (volume) {
        view_type = vk::ImageViewType::e3D;
    } else if (view_type == vk::ImageViewType::e3D) {
        view_type = info.range.extent.layers > 1 ? vk::ImageViewType::e2DArray
                                                 : vk::ImageViewType::e2D;
    } else if (view_type == vk::ImageViewType::e2D && info.range.extent.layers > 1) {
        view_type = vk::ImageViewType::e2DArray;
    }
    const vk::ImageViewCreateInfo view_ci{
        .pNext = &usage_ci,
        .image = image,
        .viewType = view_type,
        .format = format,
        .components = info.mapping == AmdGpu::IdentityMapping
                          ? vk::ComponentMapping{}
                          : LiverpoolToVK::ComponentMapping(info.mapping),
        .subresourceRange{
            .aspectMask = aspect,
            .baseMipLevel = info.range.base.level,
            .levelCount = info.range.extent.levels,
            .baseArrayLayer = info.range.base.layer,
            .layerCount = info.range.extent.layers,
        },
    };
    auto [result, view] = r.instance.GetDevice().createImageViewUnique(view_ci);
    if (result != vk::Result::eSuccess) {
        static std::atomic<u32> logged{};
        if (Sample(logged)) {
            LOG_ERROR(Render_Vulkan, "NAT-100: no view {} of image {:#x} ({})",
                      vk::to_string(format), entry.info.guest_address, vk::to_string(result));
        }
        return {};
    }
    const vk::ImageView handle = *view;
    Native::DeadHandles::Born(static_cast<VkImageView>(handle)); // FEAT-SGT-079 (free13)
    trace_view(handle,false);
    if(SceneTrace::Id())r.FrameDumpEvent(fmt::format("scene-view-created id={} handle={:#x} format={} aspect={} type={}",SceneTrace::Id(),reinterpret_cast<u64>(static_cast<VkImageView>(handle)),u32(format),u32(aspect),u32(view_type)));
    records.push_back({requested, use, std::move(view)});
    DiagNameView(stats, entry, handle); // DIAG-SGT-019
    return handle;
}


// DLSS-GT7-002: the bias temporal DLSS adds to a guest sampler (ryty_upscale.h), zero for those
// it does not apply to. As in RyGT-Team/shadgt7 PR 42, it goes to the samplers of material
// textures: filtered linearly over a mip chain. Shadow compares, point samplers and single-level
// samplers keep the game's bias.
// FIX-GT7-182: so does a sampler some instruction reads at an explicit level. Vulkan adds a
// sampler's mipLodBias to explicit levels too ("LOD Operation"), and a level the shader computed
// (GT7's roughness-to-mip reflection lookups) is not the screen-space footprint the bias
// corrects: biased, dry roads looked wet. SHADGT_DLSS_BIAS_EXPLICIT_LOD=1 biases those too.
static float TemporalSamplerBias(const AmdGpu::Sampler& sampler, bool is_depth,
                                 bool explicit_lod) {
    if (!Common::IsGt7()) {
        return 0.0f; // Merge (shadGT): GT7's temporal path only
    }
    const float bias = RytyUpscale::TemporalMipBias().load(std::memory_order_relaxed);
    if (bias == 0.0f || is_depth) {
        return 0.0f;
    }
    static const bool bias_explicit = [] {
        const char* env = std::getenv("SHADGT_DLSS_BIAS_EXPLICIT_LOD");
        return env && env[0] == '1';
    }();
    if (explicit_lod && !bias_explicit) {
        return 0.0f;
    }
    const auto linear = [](AmdGpu::Filter f) {
        return f == AmdGpu::Filter::Bilinear || f == AmdGpu::Filter::AnisoLinear;
    };
    const bool material = sampler.mip_filter != AmdGpu::MipFilter::None &&
                          sampler.MaxLod() > sampler.MinLod() && linear(sampler.xy_min_filter) &&
                          linear(sampler.xy_mag_filter) &&
                          sampler.filter_mode == AmdGpu::FilterMode::Blend;
    return material ? bias : 0.0f;
}

// FIX-GTS-503: SHADGT_SAMPLER_JUNK_FILTER=0: an S# with reserved bits set gets a sampler of its
// own, as before.
static bool SamplerJunkFilterOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_SAMPLER_JUNK_FILTER");
        return !(env && env[0] == '0');
    }();
    return on;
}

vk::Sampler NativeRenderer::SamplerFor(const AmdGpu::Sampler& original,
                                       AmdGpu::BorderColorBuffer border, bool is_depth,
                                       bool explicit_lod) {
    auto sharp = original;
    // FIX-GTS-503 (shadgt7's FIX-GT7-178): an S# with reserved bits set is not a sampler, and
    // gets the default one. A shader's sampler slots are all bound before the draw, the ones it
    // will not read too: GT7's depth-to-distance pass (ps 0x2a265dff) samples only in a branch
    // that races leave off, the game writes nothing to that slot, and what the memory held
    // before (floats, counts, addresses) came through here as some ten new sampler states a
    // second: 2,778 of the 2,839 samplers made in 6 minutes on 11-13, against 61 for everything
    // the game really reads. Reserved bits tell 64% of that junk and none of the game's 72 S#s;
    // the rest is dropped once unused (RecycleSamplers).
    if (sharp.HasReservedBits() && SamplerJunkFilterOn()) {
        sharp = AmdGpu::Sampler{};
        samplers_refused.fetch_add(1, std::memory_order_relaxed);
    }
    if (is_depth && (DiagnosticPassOptions(frame).first & 1)) {
        sharp.depth_compare_func.Assign(AmdGpu::DepthCompare::Always);
    }
    // PERF-GT7-015 (C): the samplers this thread looked up last, by raw S#, without the lock and
    // the hash map (a draw binds ~4). FIX-GTS-503: for the sampler epoch they were looked up in
    // only: the first use in a new epoch goes through MakeSampler, which marks the sampler used.
    struct CachedSampler {
        std::array<u64, 2> sharp;
        u64 extra;
        vk::Sampler sampler;
        const NativeRenderer* owner = nullptr;
        u64 epoch = 0;
        float resolution_bias{};
        u64 recycle_epoch = 0;
    };
    const float resolution_bias = TemporalSamplerBias(sharp, is_depth, explicit_lod);
    static thread_local std::array<CachedSampler, 256> cached{};
    static_assert(sizeof(AmdGpu::Sampler) == sizeof(std::array<u64, 2>));
    CachedSampler* cache = nullptr;
    std::array<u64, 2> raw;
    std::memcpy(raw.data(), &sharp, sizeof(raw));
    const bool custom = sharp.border_color_type == AmdGpu::BorderColor::Custom;
    // (explicit_lod in the key: one S# read both ways would else evict itself from its slot)
    const u64 extra = (is_depth ? 1u : 0u) | (custom ? u64(border.Address()) << 1 : 0) |
                      (explicit_lod ? u64{1} << 63 : 0);
    const u64 recycle_epoch = sampler_epoch.load(std::memory_order_acquire);
    // PERF-SGT-047 (SHADGT_SAMPLER_CACHE=0: only with SHADGT_NATIVE_NEXT=1, as before): on by
    // itself. Without it every sampler took MakeSampler's hash, memo and lock: SamplerFor was
    // 2.3% of GT7's recorder (Pro mode, Tokyo, nsys, 20-11), 0.6% with this cache. The rest of
    // SHADGT_NATIVE_NEXT stays off: its memo-slot hash cost more than XXH3 there (1.9% vs 0.9%).
    static const bool cache_on = [] {
        const char* env = std::getenv("SHADGT_SAMPLER_CACHE");
        return env && env[0] == '0' ? NextMemoEnabled() : true;
    }();
    if (cache_on) {
        cache = &cached[MemoHash(raw.data(), raw.size(), extra) & (cached.size() - 1)];
        if (cache->sampler && cache->owner == this &&
            cache->epoch == sampler_cache_epoch.load(std::memory_order_acquire) &&
            cache->recycle_epoch == recycle_epoch && cache->sharp == raw &&
            cache->extra == extra && cache->resolution_bias == resolution_bias) {
            return cache->sampler;
        }
    }
    // FIX-GTS-503: the cache epoch read before the lookup: a drop during it moves the epoch on,
    // and the entry stored here then never matches.
    const u64 cache_epoch = sampler_cache_epoch.load(std::memory_order_acquire);
    const vk::Sampler sampler = MakeSampler(sharp, border, is_depth, resolution_bias);
    if (cache) {
        *cache = {raw, extra, sampler, this, cache_epoch, resolution_bias, recycle_epoch};
    }
    return sampler;
}

// FIX-GTS-503: SHADGT_SAMPLER_RECYCLE=0: no sampler is ever destroyed, and past the limit a
// sampler already made stands in for every new state.
static bool SamplerRecycleOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_SAMPLER_RECYCLE");
        return !(env && env[0] == '0');
    }();
    return on;
}

// FIX-GTS-503: the sampler budget: the device's limit, 4000 at most with the recycling on (that
// is NVIDIA's limit; AMD's and Intel's drivers allow many more, and with their own limit the
// table would grow by the thousands of junk states an hour of racing brings and the recycling
// would never run there: one budget, so every GPU takes the path the others were checked on).
// SHADGT_TEST_SAMPLER_LIMIT=<n> (256 at least): a lower one for a test, reached within minutes.
u32 NativeRenderer::SamplerLimit() const {
    static const u32 limit = [this] {
        constexpr u32 Budget = 4000;
        const u32 reported = r.instance.GetMaxSamplerAllocationCount();
        const u32 device = SamplerRecycleOn() ? std::min(reported, Budget) : reported;
        const char* env = std::getenv("SHADGT_TEST_SAMPLER_LIMIT");
        const u32 test = env && *env ? u32(std::strtoul(env, nullptr, 10)) : 0;
        if (test == 0 || test >= device) {
            return device;
        }
        const u32 lowered = std::max<u32>(test, 256);
        LOG_WARNING(Render_Vulkan, "FIX-GTS-503: sampler limit {} for a test (the device's is {})",
                    lowered, device);
        return lowered;
    }();
    return limit;
}

// FIX-GTS-503: samplers dropped by one recycling pass, and destroyed by one call, at most. Junk
// states come some ten a second and a pass at most every two seconds: 128 a second is ample.
constexpr size_t SamplersAPass = 256;

void NativeRenderer::RecycleSamplers() {
    DrainBinder(); // FEAT-SGT-022: no set the binder keeps names a sampler dropped here
    // FIX-GTS-503 (sampler_mutex held; shadgt7's FIX-GT7-174/177, never pushed there). A sampler
    // per state, never destroyed, reached NVIDIA's 4000 within a long session, and FIX-GT7-002's
    // stand-in, the last sampler made, then served every new state to the end: Spa's trees as
    // opaque crowns (11-13), colours everywhere and a blue sky on the merge (11-17). Here the
    // samplers not handed out since the current epoch began are dropped, at most every two
    // seconds; the epoch then moves on. Each is destroyed once the GPU passed the tick.
    DestroyRetiredSamplers();
    const auto now = std::chrono::steady_clock::now();
    if (now - sampler_epoch_start < std::chrono::seconds{2}) {
        return;
    }
    const u64 epoch = sampler_epoch.load(std::memory_order_relaxed);
    const u64 tick = r.scheduler.CurrentTick() + 1;
    NoteMark(5, tick);
    // SamplersAPass at most: the first pass of a session finds everything the table took to fill,
    // and this runs under the lock every sampler lookup takes. What is left keeps its old epoch
    // and goes with the next passes.
    std::vector<const SamplerEntry*> gone;
    gone.reserve(SamplersAPass);
    for (auto it = samplers.begin(); it != samplers.end() && gone.size() < SamplersAPass;) {
        if (it->second.epoch < epoch) {
            // Kept descriptor sets written with it go before anything can bind them again
            // (PERF-GTS-375: the recorder takes the note before its next lookup).
            // Not with bindless tables: lists still to run have its heap slot, which goes with the
            // sampler (its destruction notes it).
            if (!Common::BindlessOn()) {
                Native::DeadHandles::Note(static_cast<VkSampler>(it->second.sampler->Handle()));
            }
            gone.push_back(&it->second);
            retired_samplers.emplace_back(ListMark(tick), std::move(it->second.sampler));
            it = samplers.erase(it);
        } else {
            ++it;
        }
    }
    sampler_epoch.store(epoch + 1, std::memory_order_release);
    sampler_epoch_start = now;
    sampler_stand_in_lines.clear(); // each was for the epoch that ends here
    if (!gone.empty()) {
        if (g_v1_generations.load(std::memory_order_relaxed)) [[unlikely]] { // FEAT-SGT-079 (S16, views2)
            V1GenBump(samplers_dropped, 3, gone.size());
        } else {
            samplers_dropped.fetch_add(gone.size(), std::memory_order_acq_rel);
        }
        // Every memo holding a sampler handle (the thread caches, the job draws' proofs and
        // sealed image batches) is keyed by this epoch: none outlives the drop.
        sampler_cache_epoch.fetch_add(1, std::memory_order_acq_rel);
        // The raw S#s of the dropped states go with them: their lines point at entries that no
        // longer exist. A junk S# is never asked for again, so nothing else would take its line
        // out, some ten a second in a race.
        std::ranges::sort(gone);
        std::erase_if(sampler_lookup, [&gone](const auto& raw) {
            return std::ranges::binary_search(gone, static_cast<const SamplerEntry*>(raw.second));
        });
    }
}

void NativeRenderer::DestroyRetiredSamplers() {
    // sampler_mutex held. SamplersAPass at most a call, as the drops.
    const u64 done = r.scheduler.GetWorkSemaphore()->KnownGpuTick();
    for (u32 n = 0; n < SamplersAPass && !retired_samplers.empty() &&
                    MarkFree(retired_samplers.front().first, done);
         ++n) {
        retired_samplers.pop_front();
    }
}

vk::Sampler NativeRenderer::StandInSampler(const AmdGpu::Sampler& state,
                                           AmdGpu::BorderColorBuffer border, bool is_depth) {
    // FIX-GTS-503. Only a sampler of the same kind will do: a plain one for a compare read, or
    // one with another comparison, is not a worse picture but an undefined or an inverted one.
    // Among those, what a wrong sampler costs, worst first: the levels of detail it may read
    // (11-13: leaves read from mip 6 on were opaque hulls), the border it answers with outside a
    // shadow map, its filters (11-09: blocks), then how it wraps and its anisotropy.
    const auto likeness = [&](const AmdGpu::Sampler& made) {
        int score = 0;
        if (made.min_lod.Value() == state.min_lod.Value() &&
            made.max_lod.Value() == state.max_lod.Value()) {
            score += 32;
        }
        score += made.border_color_type.Value() == state.border_color_type.Value() ? 16 : 0;
        score += made.lod_bias.Value() == state.lod_bias.Value() ? 8 : 0;
        score += made.xy_mag_filter.Value() == state.xy_mag_filter.Value() ? 4 : 0;
        score += made.xy_min_filter.Value() == state.xy_min_filter.Value() ? 4 : 0;
        score += made.mip_filter.Value() == state.mip_filter.Value() ? 4 : 0;
        score += made.clamp_x.Value() == state.clamp_x.Value() ? 1 : 0;
        score += made.clamp_y.Value() == state.clamp_y.Value() ? 1 : 0;
        score += made.clamp_z.Value() == state.clamp_z.Value() ? 1 : 0;
        score += made.max_aniso.Value() == state.max_aniso.Value() ? 1 : 0;
        return score;
    };
    SamplerEntry* best = nullptr;
    int best_score = -1;
    u64 best_key = 0;
    for (auto& [key, entry] : samplers) {
        if (entry.depth != is_depth) {
            continue;
        }
        AmdGpu::Sampler made{};
        std::memcpy(&made, entry.state.data(), sizeof(made));
        if (is_depth && made.depth_compare_func.Value() != state.depth_compare_func.Value()) {
            continue;
        }
        // The lowest key among equals: the same answer whatever order the table is walked in.
        const int score = likeness(made);
        if (score > best_score || (score == best_score && key < best_key)) {
            best = &entry;
            best_score = score;
            best_key = key;
        }
    }
    if (best) {
        best->epoch = sampler_epoch.load(std::memory_order_relaxed);
        return best->sampler->Handle();
    }
    // None of its kind in the table: one made from the state itself, outside the table (which
    // is full), one for plain reads and one a comparison at most, within the 64 the limit
    // leaves for the samplers the table doesn't count.
    auto& spare = spare_samplers[is_depth ? 1 + u32(state.depth_compare_func.Value()) : 0];
    if (!spare) {
        spare = std::make_unique<VideoCore::Sampler>(r.instance, state, border, is_depth);
    }
    return spare->Handle();
}

vk::Sampler NativeRenderer::MakeSampler(const AmdGpu::Sampler& sharp,
                                        AmdGpu::BorderColorBuffer border, bool is_depth,
                                        float resolution_bias) {
    const bool custom = sharp.border_color_type == AmdGpu::BorderColor::Custom;
    const u64 hash = XXH3_64bits(&sharp, sizeof(sharp)) ^
                     (u64(std::bit_cast<u32>(resolution_bias)) << 16) ^
                     (is_depth ? 0x9E3779B97F4A7C15ULL : 0) ^
                     (custom ? u64(border.Address()) << 1 : 0);
    static thread_local Native::EpochValueMemo<vk::Sampler> memo;
    // FIX-GTS-503: the memo holds for one cache epoch (a drop moves it) and one recycling epoch
    // (its first use in a new one goes through the table and marks the sampler used). A sampler
    // is dropped only after a whole epoch (2 s or more) nobody asked for it: a thread stopped
    // longer than that between these loads and its use could still get a dropped handle.
    const auto epoch = (sampler_cache_epoch.load(std::memory_order_acquire) << 32) +
                       sampler_epoch.load(std::memory_order_acquire);
    if (const auto found = memo.Find(this, epoch, hash)) return *found;
    std::scoped_lock lock{sampler_mutex};
    if (const auto it = sampler_lookup.find(hash); it != sampler_lookup.end()) {
        // FIX-GTS-503: handed out in this epoch; the entry is written only when the epoch
        // changed (this runs for many samplers of many draws).
        SamplerEntry& entry = *it->second;
        if (const u64 recycle = sampler_epoch.load(std::memory_order_relaxed);
            entry.epoch != recycle) {
            entry.epoch = recycle;
        }
        const vk::Sampler handle = entry.sampler->Handle();
        memo.Store(this, epoch, hash, handle);
        return handle;
    }
    if (const auto it = sampler_stand_in_lines.find(hash); it != sampler_stand_in_lines.end()) {
        // FIX-GTS-503: the stand-in this S# got, without walking the table again. With the
        // recycling on it holds for two seconds at most, then the S# is looked at afresh (a pass
        // may have made room); with it off, to the end, as the stand-in always did.
        if (it->second.epoch == sampler_epoch.load(std::memory_order_relaxed) &&
            (!SamplerRecycleOn() ||
             std::chrono::steady_clock::now() - sampler_epoch_start < std::chrono::seconds{2})) {
            ++sampler_stand_ins;
            return it->second.sampler;
        }
        sampler_stand_in_lines.erase(it);
    }
    // FIX-GT7-002: one Vulkan sampler per state the device sees. GT7's S#s differ in bits the
    // sampler doesn't use (performance hints, unused bits, the border colour table when the
    // colour isn't custom), and a sampler per raw S# passed the driver's limit (4000 on NVIDIA):
    // "Failed to create sampler: ErrorOutOfDeviceMemory" ended the game.
    AmdGpu::Sampler state{};
    state.clamp_x.Assign(sharp.clamp_x.Value());
    state.clamp_y.Assign(sharp.clamp_y.Value());
    state.clamp_z.Assign(sharp.clamp_z.Value());
    state.xy_mag_filter.Assign(sharp.xy_mag_filter.Value());
    state.xy_min_filter.Assign(sharp.xy_min_filter.Value());
    state.mip_filter.Assign(sharp.mip_filter.Value());
    if (AmdGpu::IsAnisoFilter(sharp.xy_mag_filter) || AmdGpu::IsAnisoFilter(sharp.xy_min_filter)) {
        state.max_aniso.Assign(sharp.max_aniso.Value());
    }
    if (is_depth) {
        state.depth_compare_func.Assign(sharp.depth_compare_func.Value());
    }
    state.border_color_type.Assign(sharp.border_color_type.Value());
    std::array<float, 4> custom_color{};
    if (custom) {
        state.border_color_ptr.Assign(sharp.border_color_ptr.Value());
        if (border.Address() != 0) {
            custom_color = border.Address<std::array<float, 4>*>()[sharp.border_color_ptr.Value()];
        }
    }
    // FIX-GTS-503 (shadgt7's FIX-GT7-177): the levels of detail as given, whatever the table
    // holds. Past three quarters of the limit they used to go in quarter steps, and the usual top
    // level, 0xFFF (15.996), rounded to 16 and wrapped to 0 in its 12 bits: such a sampler read
    // mip 0 alone, and a state made before no longer matched its own S#s (11-13: 70 of the 72
    // S#s GT7 really uses have that top level). The states never were the trouble: junk S#s are,
    // and those are dropped.
    state.min_lod.Assign(sharp.min_lod.Value());
    state.max_lod.Assign(sharp.max_lod.Value());
    state.lod_bias.Assign(sharp.lod_bias.Value());
    const u32 limit = SamplerLimit();
    // GFX-GT7-001 (the launcher's Texture sharpness, SHADGT_TEXTURE_LOD_BIAS=<levels>): added to every
    // sampler's bias, negative for sharper textures. Compare samplers keep theirs: a bias sharpens
    // nothing in a shadow test.
    static const float texture_lod_bias = [this] {
        const char* env = std::getenv("SHADGT_TEXTURE_LOD_BIAS");
        const float bias = env && *env ? std::strtof(env, nullptr) : 0.0f;
        if (!std::isfinite(bias) || bias == 0.0f) {
            return 0.0f;
        }
        LOG_INFO(Render_Vulkan, "GFX-GT7-001: LOD bias {} on every sampler, device limit +-{}",
                 bias, r.instance.MaxSamplerLodBias());
        return bias;
    }();
    if (texture_lod_bias != 0.0f && !is_depth) {
        // Vulkan bounds the bias's absolute value; sampler.cpp only bounds it from above.
        const float max_bias = r.instance.MaxSamplerLodBias();
        const float bias = std::clamp(state.LodBias() + texture_lod_bias, -max_bias, max_bias);
        state.lod_bias.Assign(u64(s64(std::round(bias * 256.0f))) & 0x3fff);
    }
    if (resolution_bias != 0.0f) {
        // DLSS-GT7-002: the sampler's own state carries the bias, so the pool keys on it.
        const float max_bias = r.instance.MaxSamplerLodBias();
        const float bias = std::clamp(state.LodBias() + resolution_bias, -max_bias, max_bias);
        state.lod_bias.Assign(u64(s64(std::round(bias * 256.0f))) & 0x3fff);
    }
    struct Key {
        AmdGpu::Sampler state;
        std::array<float, 4> color;
        u64 depth;
    };
    const Key key{state, custom_color, is_depth ? 1u : 0u};
    const u64 state_hash = XXH3_64bits(&key, sizeof(key));
    auto it = samplers.find(state_hash);
    if (it == samplers.end()) {
        // FIX-GTS-503: past three quarters of the limit, the samplers no longer used go first.
        const auto allocated = [&] { return samplers.size() + retired_samplers.size(); };
        if (SamplerRecycleOn() && allocated() >= limit / 4 * 3) {
            RecycleSamplers();
        }
        if (allocated() + 64 > limit && !samplers.empty()) {
            // At the limit (FIX-GTS-503: every sampler in use for two seconds or still on the
            // GPU): a sampler already made stands in (logged), rather than a failure: the one of
            // its kind that reads most like the state asked for, not the last one made (which was
            // whatever junk an unused slot held when the table filled). Not memoized: its line
            // holds for this epoch only.
            ++sampler_stand_ins;
            static std::atomic<u32> logged{};
            if (Sample(logged)) {
                LOG_ERROR(Render_Vulkan, "FIX-GT7-002: {} samplers, the device's limit is {}",
                          allocated(), limit);
            }
            const vk::Sampler stand_in = StandInSampler(state, border, is_depth);
            if (sampler_stand_in_lines.size() > (1u << 16)) {
                sampler_stand_in_lines.clear();
            }
            sampler_stand_in_lines.insert_or_assign(
                hash, StandInLine{stand_in, sampler_epoch.load(std::memory_order_relaxed)});
            return stand_in;
        }
        it = samplers
                 .emplace(state_hash,
                          SamplerEntry{std::make_unique<VideoCore::Sampler>(r.instance, state,
                                                                            border, is_depth),
                                       0, {state.raw0, state.raw1}, is_depth})
                 .first;
        ++samplers_made;
        Native::LockTime::NoteOrdered(Native::LockTime::OrdSampler); // FEAT-SGT-079 (ordered1)
    }
    Native::LockTime::NoteOrdered(Native::LockTime::OrdSamplerBook); // FEAT-SGT-079 (ordered1)
    it->second.epoch = sampler_epoch.load(std::memory_order_relaxed); // FIX-GTS-503
    if (sampler_lookup.size() > (1u << 20)) {
        sampler_lookup.clear();
    }
    sampler_lookup.insert_or_assign(hash, &it->second);
    const vk::Sampler handle = it->second.sampler->Handle();
    memo.Store(this, epoch, hash, handle);
    return handle;
}

} // namespace Vulkan
