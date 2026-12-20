// REFACTOR-SGT-308: Rasterizer's rendering, copies and memory, moved from vk_rasterizer.cpp.
#include "video_core/renderer_vulkan/vk_rasterizer_internal.h"

namespace Vulkan {


RenderState Rasterizer::BeginRendering(const GraphicsPipeline* pipeline) {
    ctx->dlssNativeDraw = false;
    ctx->attachment_feedback_loop = {};
    const auto& regs = liverpool->DrawRegs();
    const auto& key = pipeline->GetGraphicsKey();
    RenderState state;
    state.width = instance.GetMaxFramebufferWidth();
    state.height = instance.GetMaxFramebufferHeight();
    state.num_layers = std::numeric_limits<u16>::max();
    state.num_color_attachments = std::bit_width(key.mrt_mask);
    for (auto cb = 0u; cb < state.num_color_attachments; ++cb) {
        auto& [image_id, desc] = ctx->cb_descs[cb];
        if (!image_id) {
            state.color_attachments[cb] = {};
            continue;
        }
        auto* image = &texture_cache.GetImage(image_id);
        if (image->binding.needs_rebind) {
            image_id = ctx->bound_images.emplace_back(texture_cache.FindImage(desc));
            image = &texture_cache.GetImage(image_id);
        }
        texture_cache.UpdateImage(image_id);
        runtime.SetBackingSamples(image, key.color_samples[cb]);
        const auto& image_view = texture_cache.FindRenderTarget(image_id, desc);
        const auto slice = image_view.info.range.base.layer;
        const auto mip = image_view.info.range.base.level;

        {
            // DIAG-139: render targets in GT Sport's frosted-glass scratch memory.
            static const bool diag_frosted = [] {
                const char* env = Common::DiagEnv("SHADGT_DIAG_FROSTED");
                return env && env[0] == '1';
            }();
            if (cb == 0) {
                t_frosted_rt = diag_frosted && image->info.guest_address == 0x1009bc0000 &&
                               image->info.size.width == 960 && image->info.size.height == 200;
            }
            if (diag_frosted && image->info.guest_address == 0x1009bc0000 &&
                image->info.size.width == 960) {
                static auto last = std::chrono::steady_clock::now();
                static u32 in_window = 0;
                const auto now = std::chrono::steady_clock::now();
                if (now - last > std::chrono::milliseconds(250)) {
                    last = now;
                    in_window = 0;
                }
                if (RytyGtsInRace() || in_window++ < 4) {
                    LOG_WARNING(Render_Vulkan,
                                "DIAG-139: frame {} render target image {} at {:#x} {}x{} fmt {} "
                                "contents {} race {}",
                                g_prepared_frames.load(std::memory_order_relaxed), image_id.index, image->info.guest_address, image->info.size.width,
                                image->info.size.height, u32(image->info.pixel_format),
                                image->contents_version, RytyGtsInRace());
                }
            }
        }
        const auto& col_buf = regs.color_buffers[cb];
        const bool is_clear = texture_cache.IsMetaCleared(col_buf.CmaskAddress(), slice);
        texture_cache.TouchMeta(col_buf.CmaskAddress(), slice, false);
        if (DiagHistoryEnabled() && image->info.size.width >= 128 &&
            (image->info.pixel_format == vk::Format::eR16G16B16A16Sfloat ||
             image->info.pixel_format == vk::Format::eB10G11R11UfloatPack32 ||
             image->info.pixel_format == vk::Format::eR16Sfloat)) {
            // DIAG-105: the first draws into each float render target: whether its CMASK said
            // cleared, for GT Sport's pink effect rectangles.
            static std::mutex mutex;
            static std::unordered_map<u64, u32> seen;
            std::scoped_lock lock{mutex};
            if (seen.size() < 20000 && seen[image->image_uid]++ < 2) {
                LOG_WARNING(Render_Vulkan,
                            "DIAG-105: uid {} {:#x} {}x{} {} cmask {:#x} fast clear {} "
                            "clear {} cleared {} ver {}",
                            image->image_uid, image->info.guest_address, image->info.size.width,
                            image->info.size.height, vk::to_string(image->info.pixel_format),
                            col_buf.CmaskAddress(), bool(col_buf.info.fast_clear),
                            is_clear, seen[image->image_uid], image->contents_version);
            }
        }

        if (image->binding.is_bound) {
            ASSERT_MSG(!image->binding.force_general,
                       "Having image both as storage and render target is unsupported");
            runtime.FlushBarriers();
            ctx->needs_barrier |=
                runtime.Transit(image,
                                instance.IsAttachmentFeedbackLoopLayoutSupported()
                                    ? vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT
                                    : vk::ImageLayout::eGeneral,
                                vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                vk::AccessFlagBits2::eColorAttachmentWrite |
                                    vk::AccessFlagBits2::eColorAttachmentRead);
            ctx->attachment_feedback_loop |= vk::ImageAspectFlagBits::eColor;
        } else {
            ctx->needs_barrier |= runtime.Transit(image, vk::ImageLayout::eColorAttachmentOptimal,
                                             vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                             vk::AccessFlagBits2::eColorAttachmentWrite |
                                                 vk::AccessFlagBits2::eColorAttachmentRead,
                                             desc.view_info.range);
        }

        state.width = std::min<u32>(state.width, std::max(image->info.size.width >> mip, 1u));
        state.height = std::min<u32>(state.height, std::max(image->info.size.height >> mip, 1u));
        state.num_layers = std::min<u32>(state.num_layers, image_view.info.range.extent.layers);

        const auto clear_value =
            is_clear ? LiverpoolToVK::ColorBufferClearValue(col_buf) : vk::ClearValue{};
        auto& attachment = state.color_attachments[cb];
        attachment.image_view = *image_view.image_view;
        attachment.image_layout = image->backing->state.layout;
        attachment.clear_value = clear_value.color.uint32;
        attachment.is_clear = is_clear;

        image->usage.render_target = 1u;
    }
    for (u32 cb = state.num_color_attachments; cb < state.color_attachments.size(); ++cb) {
        state.color_attachments[cb] = {};
    }

    if (auto image_id = ctx->db_desc.first; image_id) {
        auto& desc = ctx->db_desc.second;
        const auto htile_address = regs.depth_htile_data_base.GetAddress();
        const auto& image_view = texture_cache.FindDepthTarget(image_id, desc);
        auto& image = texture_cache.GetImage(image_id);

        const auto slice = image_view.info.range.base.layer;
        const auto clear_aspects = DepthStencilClearAspects(
            regs.depth_buffer, regs.depth_control, regs.depth_render_control,
            texture_cache.IsMetaCleared(htile_address, slice));
        const bool is_depth_clear = bool(clear_aspects & vk::ImageAspectFlagBits::eDepth);
        const bool is_stencil_clear = bool(clear_aspects & vk::ImageAspectFlagBits::eStencil);
        texture_cache.TouchMeta(htile_address, slice, false);
        ASSERT(desc.view_info.range.extent.levels == 1 && !image.binding.needs_rebind);

        const bool has_stencil = image.info.props.has_stencil;
        // Stencil writes can be enabled while depth writes are off.
        const bool stencil_write =
            has_stencil &&
            (is_stencil_clear || (regs.depth_control.stencil_enable && !desc.view_info.is_storage));
        const auto new_layout = DepthAttachmentLayout(
            has_stencil, desc.view_info.is_storage || is_depth_clear, stencil_write,
            image.binding.is_bound, instance.IsAttachmentFeedbackLoopLayoutSupported());
        if (image.binding.is_bound &&
            (desc.view_info.is_storage || is_depth_clear || stencil_write)) {
            ctx->attachment_feedback_loop |= image.aspect_mask;
        }
        ctx->needs_barrier |=
            runtime.Transit(&image, new_layout,
                            vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                vk::PipelineStageFlagBits2::eLateFragmentTests |
                                (image.binding.is_bound ? vk::PipelineStageFlagBits2::eAllGraphics
                                                        : vk::PipelineStageFlagBits2::eNone),
                            vk::AccessFlagBits2::eDepthStencilAttachmentWrite |
                                vk::AccessFlagBits2::eDepthStencilAttachmentRead |
                                (image.binding.is_bound ? vk::AccessFlagBits2::eShaderRead
                                                        : vk::AccessFlagBits2::eNone),
                            desc.view_info.range);

        state.width = std::min<u32>(state.width, image.info.size.width);
        state.height = std::min<u32>(state.height, image.info.size.height);
        state.num_layers = std::min<u32>(state.num_layers, image_view.info.range.extent.layers);

        auto& attachment = state.depth_stencil_attachment;
        attachment.image_view = *image_view.image_view;
        attachment.image_layout = image.backing->state.layout;
        attachment.clear_value = {};
        attachment.is_clear = 0;

        if (regs.depth_buffer.DepthValid()) {
            attachment.clear_value[0] = is_depth_clear ? std::bit_cast<u32>(regs.depth_clear) : 0u;
            attachment.has_depth = true;
            attachment.depth_clear = is_depth_clear;
        }
        if (regs.depth_buffer.StencilValid()) {
            attachment.clear_value[1] = is_stencil_clear ? regs.stencil_clear : 0u;
            attachment.has_stencil = true;
            attachment.stencil_clear = is_stencil_clear;
        }

        image.usage.depth_target = true;
    } else {
        state.depth_stencil_attachment = {};
    }

    if (state.num_layers == std::numeric_limits<u16>::max()) {
        state.num_layers = 1;
    }

    return state;
}

#ifdef RYTY_GPU
void Rasterizer::prepareNativeHud(RenderState& state) {
    if (!temporalDlss.Enabled() || !ctx->cb_descs[0].image_id) return;
    auto& display = texture_cache.GetImage(ctx->cb_descs[0].image_id);
    const u64 frame = g_prepared_frames.load(std::memory_order_relaxed);
    if (state.num_color_attachments == 1 && !ctx->db_desc.first) {
        ctx->dlssNativeDraw = temporalDlss.OverrideHud(frame, display.image_uid, state);
    } else {
        temporalDlss.FallbackHud(frame, display, state.color_attachments[0].image_layout);
    }
    if (ctx->dlssNativeDraw) {
        ctx->dlssNativeUid = display.image_uid;
        ctx->attachment_feedback_loop &= ~vk::ImageAspectFlagBits::eColor;
    }
}
#endif

void Rasterizer::Resolve() {
    const auto& mrt0_hint = liverpool->DrawCbExtent(0);
    const auto& mrt1_hint = liverpool->DrawCbExtent(1);
    VideoCore::TextureCache::ImageDesc mrt0_desc{liverpool->DrawRegs().color_buffers[0], mrt0_hint};
    VideoCore::TextureCache::ImageDesc mrt1_desc{liverpool->DrawRegs().color_buffers[1], mrt1_hint};
    auto& mrt0_image = texture_cache.GetImage(texture_cache.FindImage(mrt0_desc, true));
    auto& mrt1_image = texture_cache.GetImage(texture_cache.FindImage(mrt1_desc, true));
    if (FrameDumpActive()) {
        FrameDumpEvent(fmt::format("resolve {:#x} {}x{} x{} -> {:#x} {}x{} x{}", // NAT-122
                                   mrt0_image.info.guest_address, mrt0_image.info.size.width,
                                   mrt0_image.info.size.height, mrt0_image.info.num_samples,
                                   mrt1_image.info.guest_address, mrt1_image.info.size.width,
                                   mrt1_image.info.size.height, mrt1_image.info.num_samples));
    }

    ScopeMarkerBegin(fmt::format("Resolve:MRT0={:#x}:MRT1={:#x}",
                                 liverpool->DrawRegs().color_buffers[0].Address(),
                                 liverpool->DrawRegs().color_buffers[1].Address()));
    runtime.ResolveImage(&mrt0_image, &mrt1_image, mrt0_desc.view_info.range,
                         mrt1_desc.view_info.range);
    ScopeMarkerEnd();
}

void Rasterizer::DepthStencilCopy(bool is_depth, bool is_stencil) {
    auto& regs = liverpool->DrawRegs();

    auto read_desc = VideoCore::TextureCache::ImageDesc(
        regs.depth_buffer, regs.depth_view, regs.depth_control,
        regs.depth_htile_data_base.GetAddress(), liverpool->DrawDbExtent(), false);
    auto write_desc = VideoCore::TextureCache::ImageDesc(
        regs.depth_buffer, regs.depth_view, regs.depth_control,
        regs.depth_htile_data_base.GetAddress(), liverpool->DrawDbExtent(), true);

    auto& read_image = texture_cache.GetImage(texture_cache.FindImage(read_desc));
    auto& write_image = texture_cache.GetImage(texture_cache.FindImage(write_desc));

    VideoCore::SubresourceRange sub_range;
    sub_range.base.layer = liverpool->DrawRegs().depth_view.slice_start;
    sub_range.extent.layers = liverpool->DrawRegs().depth_view.NumSlices() - sub_range.base.layer;

    ScopeMarkerBegin(fmt::format(
        "DepthStencilCopy:DR={:#x}:SR={:#x}:DW={:#x}:SW={:#x}", regs.depth_buffer.DepthAddress(),
        regs.depth_buffer.StencilAddress(), regs.depth_buffer.DepthWriteAddress(),
        regs.depth_buffer.StencilWriteAddress()));

    runtime.CopyDepthStencil(&read_image, &write_image, sub_range);

    ScopeMarkerEnd();
}

void Rasterizer::FillBuffer(VAddr address, u32 num_bytes, u32 value, bool is_gds) {
    if (num_bytes == 0) {
        return;
    }
#ifdef RYTY_GPU
    if (native) {
        native->FillBuffer(address, num_bytes, value, is_gds); // NAT-100
        return;
    }
#endif
    ASSERT_MSG(address % 4 == 0 && num_bytes % 4 == 0,
               "FillBuffer address and size must be a multiple of 4 bytes");
    if (!is_gds) {
        const bool meta = texture_cache.ClearMeta(address);
        if (FrameDumpActive()) {
            FrameDumpEvent(fmt::format("fill {:#x}+{:#x} = {:#x}{}", address, num_bytes, value,
                                       meta ? " (metadata clear)" : ""));
        }
        if (DiagHistoryEnabled()) {
            // DIAG-105: fills, and whether they cleared a known CMASK/HTILE.
            static std::atomic<u32> logged{};
            if (logged++ < 3000) {
                LOG_WARNING(Render_Vulkan, "DIAG-105: fill {:#x}+{:#x} value {:#x} meta {}",
                            address, num_bytes, value, meta);
            }
        }
        const bool cpu_path = !buffer_cache.IsRegionGpuModified(address, num_bytes) &&
                              !buffer_cache.HasGpuImageAlias(address, num_bytes);
        if (cpu_path) {
            u32* buffer = std::bit_cast<u32*>(address);
            Core::MemoryManager::NoteEmulatorWrite(address, num_bytes, &value);
            std::fill(buffer, buffer + (num_bytes / sizeof(u32)), value);
            VideoCore::BumpUploadEpoch();
            return;
        }
    }
    const auto [buffer, offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (is_gds) {
            return {buffer_cache.GetGdsBuffer(), address};
        }
        VideoCore::g_gpu_write_kind = "FillBuffer";
        VideoCore::g_gpu_write_tag = value;
        return buffer_cache.ObtainBuffer(address, num_bytes, true);
    }();
    if (!is_gds) {
        texture_cache.InvalidateMemoryFromGPU(address, num_bytes);
    }
    runtime.FillBuffer(buffer, offset, num_bytes, value);
}

void Rasterizer::CopyBuffer(VAddr dst, VAddr src, u32 num_bytes, bool dst_gds, bool src_gds) {
    if (num_bytes == 0) {
        return;
    }
#ifdef RYTY_GPU
    if (native) {
        native->CopyBuffer(dst, src, num_bytes, dst_gds, src_gds); // NAT-100
        return;
    }
#endif
    if (FrameDumpActive()) {
        FrameDumpEvent(fmt::format("copy {:#x}{} <- {:#x}{} ({:#x} bytes)", dst,
                                   dst_gds ? " (GDS)" : "", src, src_gds ? " (GDS)" : "",
                                   num_bytes)); // NAT-117
    }
    if (!dst_gds && !buffer_cache.IsRegionGpuModified(dst, num_bytes) &&
        !buffer_cache.HasGpuImageAlias(dst, num_bytes)) {
        if (!src_gds && !buffer_cache.IsRegionGpuModified(src, num_bytes) &&
            !buffer_cache.HasGpuImageAlias(src, num_bytes)) {
            // Both buffers were not transferred to GPU yet. Can safely copy in host memory.
            std::memcpy(std::bit_cast<void*>(dst), std::bit_cast<void*>(src), num_bytes);
            VideoCore::BumpUploadEpoch();
            return;
        }
    }
    const auto* gds_buffer = buffer_cache.GetGdsBuffer();
    const auto [src_buffer, src_offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (src_gds) {
            return {gds_buffer, src};
        }
        return buffer_cache.ObtainBuffer(src, num_bytes, false, true);
    }();
    const auto [dst_buffer, dst_offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (dst_gds) {
            return {gds_buffer, dst};
        }
        VideoCore::g_gpu_write_kind = src_gds ? "CopyBuffer from GDS" : "CopyBuffer from";
        VideoCore::g_gpu_write_tag = src;
        return buffer_cache.ObtainBuffer(dst, num_bytes, true, true);
    }();
    if (!dst_gds) {
        texture_cache.InvalidateMemoryFromGPU(dst, num_bytes);
    }
    const vk::BufferCopy copy = {
        .srcOffset = src_offset,
        .dstOffset = dst_offset,
        .size = num_bytes,
    };
    runtime.CopyBuffer(src_buffer, dst_buffer, std::span{&copy, 1});
    if (src_gds && !dst_gds) {
        // PERF-009: GT Sport copies GDS counters to memory that its CPU then touches every frame.
        buffer_cache.RecordGdsReadback(dst, src, num_bytes);
    }
}

u32 Rasterizer::ReadDataFromGds(u32 gds_offset) {
#ifdef RYTY_GPU
    if (native) {
        return native->ReadGds(gds_offset); // NAT-100
    }
#endif
    auto* gds_buf = buffer_cache.GetGdsBuffer();
    u32 value;
    std::memcpy(&value, gds_buf->mapped_data.data() + gds_offset, sizeof(u32));
    return value;
}

void Rasterizer::OnCpuStack(VAddr addr, u64 size) {
#ifdef RYTY_GPU
    if (native) {
        native->OnCpuStack(addr, size);
        return;
    }
#endif
    InvalidateMemory(addr, size);
}
bool Rasterizer::InvalidateMemory(VAddr addr, u64 size, bool assume_locks, u64 exact_write_size) {
    if (!IsMapped(addr, size)) {
        // Not GPU mapped memory, can skip invalidation logic entirely.
        return false;
    }
#ifdef RYTY_GPU
    if (native) {
        native->OnCpuWrite(addr, size, exact_write_size); // NAT-105, NAT-109
        return true;
    }
#endif
    buffer_cache.InvalidateMemory(addr, size, assume_locks, exact_write_size);
    texture_cache.InvalidateMemory(addr, size);
    return true;
}

void Rasterizer::WaitForEarlyFences(VAddr page) {
    liverpool->WaitForEarlyFences(page);
}

void Rasterizer::WaitForGuard(VAddr page) {
    liverpool->WaitForGuard(page);
}

bool Rasterizer::CanWriteThrough(VAddr addr, u64 size) {
#ifdef RYTY_GPU
    if (native) {
        return false; // NAT-105: writes to watched pages always reach OnCpuWrite
    }
#endif
    const VAddr page = Common::AlignDown(addr, VAddr{4096});
    if (texture_cache.AnyImageInRegion(page, 4096)) {
        return false;
    }
    return buffer_cache.CanWriteThrough(addr, size);
}

void Rasterizer::FinishWriteThrough(VAddr page, std::span<const u8> before, VAddr store,
                                    u64 store_size) {
    buffer_cache.FinishWriteThrough(page, before, store, store_size);
}

bool Rasterizer::ReadMemory(VAddr addr, u64 size, bool assume_locks) {
    if (!IsMapped(addr, size)) {
        // Not GPU mapped memory, can skip invalidation logic entirely.
        return false;
    }
    buffer_cache.ReadMemory(addr, size, false, assume_locks);
    return true;
}

bool Rasterizer::IsMapped(VAddr addr, u64 size) {
    if (size == 0) {
        // There is no memory, so not mapped.
        return false;
    }
    if (static_cast<u64>(addr) > std::numeric_limits<u64>::max() - size) {
        // Memory range wrapped the address space, cannot be mapped.
        return false;
    }
    const auto range = decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);

    Common::RecursiveSharedLock lock{mapped_ranges_mutex};
#ifdef RYTY_GPU
    // Ryty reports mappings only once libSceVideoOut and the rasterizer exist, so memory the game
    // mapped earlier is missing here, yet the page manager tracks it. A CPU write fault there was
    // declined, Ryty then unprotected the whole 16 KB view, and the caches kept stale copies
    // (exploded geometry, wrong glyphs). Committed guest memory counts as mapped.
    return boost::icl::contains(mapped_ranges, range) || memory->IsValidMapping(addr, size);
#else
    return boost::icl::contains(mapped_ranges, range);
#endif
}

void Rasterizer::MapMemory(VAddr addr, u64 size) {
    if (size && Common::GuestMappingWritebackGate().ProtocolAvailable()) {
        tsharp_epoch.fetch_add(1, std::memory_order_release);
#ifdef RYTY_GPU
        if (native) native->OnNewMapping(addr, size);
        else
#endif
        if (auto* direct = buffer_cache.GetDirectMemory()) direct->OnUnmap(addr, size);
        buffer_cache.InvalidateNewMapping(addr, size);
    }
    buffer_cache.NoteArenaMapping(addr, size);
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_ranges += decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    }
}

void Rasterizer::RegisterMemory(VAddr addr, u64 size) {
    page_manager.OnGpuMap(addr, size);
}

bool Rasterizer::IsMappedStart(VAddr address) {
    // FIX-046: only an address outside the guest address space is refused; that is what stops
    // page tracking (Protect: "out of bounds"). A first version also required the start to be in
    // a mapped area (FIX-027's test) and refused GT Sport's 105 MB GPU resource at 0x2900000000
    // (likely its shadow map; shadows broke in Lance's 22:18 run).
#ifdef RYTY_GPU
    // Ryty's IsValidMapping asks Windows whether the page is committed, which refused that same
    // resource: it is never CPU-mapped. Anything in Ryty's guest arena counts as guest address
    // space, as in shadGT; reads of its uncommitted parts give zeros.
    constexpr VAddr GuestArenaBase = 0x200000000;
    constexpr VAddr GuestArenaEnd = 0xFC00000000;
    if (address >= GuestArenaBase && address < GuestArenaEnd) {
        return true;
    }
#endif
    return memory->IsValidMapping(address);
}

void Rasterizer::OnNewMapping(VAddr addr, u64 size) {
    // FIX-GT7-077: Ryty reports an unmap before it unmaps. A texture still in use was uploaded again
    // in between, from views imported then: aliases of the old pages, which nothing dropped at the
    // map that followed. GT7 streams its track textures into partially resident memory and gives
    // the freed pages to other textures: the near asphalt showed their tiles (flat green, red or
    // blue road, 64 KB tiles of masks and normal maps) until those pages were unmapped again, often
    // a lap later. Views still there at a map are stale: the range is treated as unmapped first.
    // Without them, textures there are still uploaded again: uploaded while nothing was mapped,
    // they hold zeros, and memory mapped with its data already in it writes nothing they would
    // see. SHADGT_MAP_DROPS_COPIES=0: as before (stale views are still counted in the log; imports
    // that failed in the range are retried).
    static const bool enabled = [] {
        const char* env = std::getenv("SHADGT_MAP_DROPS_COPIES");
        return !(env && env[0] == '0');
    }();
    if (size == 0) {
        return;
    }
    if (auto* direct = buffer_cache.GetDirectMemory(); direct && direct->ViewsOver(addr, size)) {
        static std::atomic<u32> stale{};
        if (const u32 n = ++stale; n <= 40 || n % 100 == 0) {
            LOG_WARNING(Render_Vulkan,
                        "FIX-GT7-077: views of what was mapped before at {:#x}+{:#x} {} at its new "
                        "mapping ({} so far)",
                        addr, size, enabled ? "dropped" : "kept (SHADGT_MAP_DROPS_COPIES=0)", n);
        }
        if (enabled) {
            UnmapMemory(addr, size);
#ifdef RYTY_GPU
            // FIX-GT7-086: UnmapMemory marks the textures before direct->OnUnmap drops the views,
            // so an upload recorded in between read the old pages and took the mark. They are
            // marked again now that the views are gone.
            if (native) {
                native->OnNewMapping(addr, size);
            }
#endif
        }
        return;
    }
    if (!enabled) {
        return;
    }
#ifdef RYTY_GPU
    if (native) {
        native->OnNewMapping(addr, size);
    }
#endif
}

void Rasterizer::UnmapMemory(VAddr addr, u64 size) {
    if (Common::GuestMappingWritebackGate().ProtocolAvailable()) buffer_cache.MarkMappingUnavailable(addr, size);
    Native::SlowCallTrace<5> trace{true, "guest-unmap",
        {"native-invalidate", "import-invalidate", "buffer-invalidate", "gpu-command-sync", "mapped-ranges"}};
    trace.Next(0, addr, size);
    tsharp_epoch.fetch_add(1, std::memory_order_release); // FIX-046
    g_guest_unmaps.fetch_add(1, std::memory_order_release); // FIX-GTS-361
#ifdef RYTY_GPU
    if (native) {
        native->OnUnmap(addr, size); // NAT-100
    }
#endif
    trace.Next(1);
    if (auto* direct = buffer_cache.GetDirectMemory()) {
        direct->OnUnmap(addr, size); // D1
    }
    trace.Next(2);
    buffer_cache.InvalidateMemory(addr, size);
    // FIX-026: the texture cache has no cache-wide lock since upstream #5219; freeing images here
    // on a game thread raced with the GPU thread freeing the same image ("Trying to unregister an
    // already unregistered image" when starting a race). Free them on the GPU thread and wait,
    // as CPU fault flushes already do. -DisablePerf 35 frees them here.
    static const bool unmap_on_gpu_thread = Common::PerfFeatureEnabled(35);
    const auto release_unmapped = [&] {
        Native::SlowCallTrace<2> inner{true, "guest-unmap-gpu-work", {"texture-invalidate", "arena-release"}};
        inner.Next(0, addr, size);
        texture_cache.UnmapMemory(addr, size);
        inner.Next(1);
        buffer_cache.ReleaseUnmappedArenaMemory(addr, size);
    };
    trace.Next(3);
    if (unmap_on_gpu_thread && !IsGpuThread()) {
        liverpool->SendCommand<true>(release_unmapped);
    } else {
        release_unmapped();
    }
    trace.Next(4);
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_ranges -= decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    }
}

} // namespace Vulkan
