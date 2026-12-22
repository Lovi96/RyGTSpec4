// REFACTOR-SGT-308: NativeRenderer's draw and dispatch probes, captures and texture history (diagnostics), moved from vk_rasterizer_native.cpp.
#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"

namespace Vulkan {

void RytyWatchDump(std::string label);                                           // DIAG-193

void NativeRenderer::ProbeDraw(const Targets& targets, const AmdGpu::Regs& regs) {
    // DIAG-170 (diagnosis, SHADGT_PROBE_AT=<x>,<y>[,<y2>] with SHADGT_WATCH_DRAW_TEXTURE): after
    // each draw DIAG-169 matches, 16x16 blocks of its first colour target at (x, y) and, in
    // targets that tall, (x, y2), read back from the GPU and logged with the frame (one line
    // per frame says which display buffer it shows), to see which draw of a glitched frame
    // went wrong.
    static const std::array<u32, 3> at = [] {
        std::array<u32, 3> a{};
        if (const char* env = Common::DiagEnv("SHADGT_PROBE_AT"); env && *env) {
            std::sscanf(env, "%u,%u,%u", &a[0], &a[1], &a[2]);
        }
        return a;
    }();
    const Native::ImageEntry* sampled = std::exchange(probe_sampled, nullptr);
    if (!sampled || (at[0] == 0 && at[1] == 0) || !targets.colors[0] ||
        !targets.colors[0]->image || draw_probes.size() >= 4096) {
        return;
    }
    Native::LockTime::FreeTakeAt(Native::LockTime::PointProbe); // FEAT-SGT-079 (free21): `mutex`'s
    const Native::ImageEntry& target = *targets.colors[0];
    const auto& desc = target.image->Desc();
    const u32 bits = target.info.num_bits;
    {
        // The state the draw was recorded with.
        const auto& d = Ctx().stream.dynamic;
        probe_bound += fmt::format(" | pipe {:x}", u64(static_cast<VkPipeline>(Ctx().stream.pipelines.handles[0])) & 0xffffff);
        for (const auto& v : d.viewports) {
            probe_bound += fmt::format(" vp {}/{} {}x{} {}..{}", v.x, v.y, v.width, v.height,
                                       v.minDepth, v.maxDepth);
        }
        for (const auto& sc : d.scissors) {
            probe_bound += fmt::format(" sc {}/{} {}x{}", sc.offset.x, sc.offset.y,
                                       sc.extent.width, sc.extent.height);
        }
        probe_bound += fmt::format(" z {}{} st {} cull {} wm {:x} fb {} rd {} att {:x}/{} {}x{} cl {}",
                                   d.depth_test_enabled, d.depth_write_enabled,
                                   d.stencil_test_enabled, u32(d.cull_mode),
                                   u32(d.color_write_masks[0]), u32(d.feedback_loop_enabled),
                                   d.rasterizer_discard_enable,
                                   u64(static_cast<VkImageView>(targets.state.color_attachments[0].image_view)) & 0xffffff,
                                   targets.state.num_color_attachments, targets.state.width,
                                   targets.state.height,
                                   targets.state.color_attachments[0].is_clear);
        // The depth test as the registers have it.
        const auto& vp = regs.viewports[0];
        probe_bound += fmt::format(
            " | zfunc {} cmp {} zclip near/far off {}/{} clamp off {} zscale {} zoffset {} "
            "zmin {} zmax {} depth att {:x}",
            u32(regs.depth_control.depth_func), u32(Ctx().stream.dynamic.depth_compare_op),
            u32(regs.clipper_control.zclip_near_disable),
            u32(regs.clipper_control.zclip_far_disable),
            u32(regs.depth_render_override.disable_viewport_clamp), vp.zscale, vp.zoffset,
            regs.viewport_depths[0].zmin, regs.viewport_depths[0].zmax,
            u64(static_cast<VkImageView>(targets.state.depth_stencil_attachment.image_view)) &
                0xffffff);
    }
    if ((bits != 32 && bits != 64) || desc.width < at[0] + 16) {
        return;
    }
    if (probe_frame != frame) {
        probe_frame = frame;
        probe_draw = 0;
    }
    std::array<u32, 2> rows{at[1], at[2] != 0 && desc.height >= at[2] + 16 ? at[2] : at[1]};
    if (desc.height < rows[0] + 16) {
        return;
    }
    const u64 block = 16 * 16 * (bits / 8);
    constexpr u64 Extra = 2 * 512 + 4096 + 2 * 512 + 1024; // buffers, sampled, vertices, depth
    auto buffer = device->CreateBuffer({.size = block * 2 + Extra,
                                        .usage = Native::Rhi::BufferUsageStorage |
                                                 Native::Rhi::BufferUsageTransferDst,
                                        .memory = Native::Rhi::MemoryKind::Readback,
                                        .name = "draw probe"});
    if (!buffer || !buffer->Mapped()) {
        return;
    }
    Begin();
    GlobalBarrier();
    for (u32 i = 0; i < 2; ++i) {
        Ctx().stream.cmd.copyImageToBuffer(
            vk::Image{Handle<VkImage_T>(target.image->NativeHandle())}, vk::ImageLayout::eGeneral,
            vk::Buffer{Handle<VkBuffer_T>(buffer->NativeHandle())},
            vk::BufferImageCopy{.bufferOffset = block * i,
                                .imageSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor,
                                                  .mipLevel = 0,
                                                  .baseArrayLayer = 0,
                                                  .layerCount = 1},
                                .imageOffset = {s32(at[0]), s32(rows[i]), 0},
                                .imageExtent = {16, 16, 1}});
    }
    // What the draw's buffers held in guest memory when it ran (as reads in place see them),
    // and a corner of what it sampled.
    u32 extra = 0;
    std::array<u32, 2> lengths{};
    const u32 texture_bytes = sampled->info.props.is_block ? 256 : 16 * 16 * sampled->info.num_bits / 8;
    if (auto* direct = r.buffer_cache.GetDirectMemory()) {
        for (u32 i = 0; i < Ctx().probe_buffers.size(); ++i) {
            const auto [address, size] = Ctx().probe_buffers[i];
            if (direct->EnsureImported(address, size)) {
                if (const auto found = direct->FindBuffer(address, size)) {
                    Ctx().stream.cmd.copyBuffer(found->first->Handle(),
                                          vk::Buffer{Handle<VkBuffer_T>(buffer->NativeHandle())},
                                          vk::BufferCopy{.srcOffset = found->second,
                                                         .dstOffset = block * 2 + 512 * i,
                                                         .size = std::min<u64>(size, 512)});
                    extra |= 1u << i;
                    lengths[i] = u32(std::min<u64>(size, 512));
                }
            }
        }
    }
    if (sampled->image && sampled->image->Desc().width >= 16 &&
        sampled->image->Desc().height >= 16 && texture_bytes <= 4096) {
        Ctx().stream.cmd.copyImageToBuffer(
            vk::Image{Handle<VkImage_T>(sampled->image->NativeHandle())},
            vk::ImageLayout::eGeneral, vk::Buffer{Handle<VkBuffer_T>(buffer->NativeHandle())},
            vk::BufferImageCopy{.bufferOffset = block * 2 + 1024,
                                .imageSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor,
                                                  .mipLevel = 0,
                                                  .baseArrayLayer = 0,
                                                  .layerCount = 1},
                                .imageOffset = {s32(std::min<u32>(at[0] / 2, sampled->image->Desc().width - 16) & ~15u),
                                                s32(std::min<u32>(at[1] / 2, sampled->image->Desc().height - 16) & ~15u), 0},
                                .imageExtent = {16, 16, 1}});
        extra |= 4;
    }
    std::array<u32, 2> vertex_lengths{};
    std::string vertex_recorded;
    for (u32 i = 0; i < Ctx().probe_vertices.size(); ++i) {
        const auto& pv = Ctx().probe_vertices[i];
        Ctx().stream.cmd.copyBuffer(pv.buffer, vk::Buffer{Handle<VkBuffer_T>(buffer->NativeHandle())},
                              vk::BufferCopy{.srcOffset = pv.offset,
                                             .dstOffset = block * 2 + 1024 + 4096 + 512 * i,
                                             .size = pv.size});
        vertex_lengths[i] = u32(pv.size);
        vertex_recorded += fmt::format(" v{:#x}+{:#x} how {} {:016x} [{:08x} {:08x} {:08x} {:08x}]",
                                       pv.base, pv.size, pv.how, pv.hash, pv.head[0], pv.head[1],
                                       pv.head[2], pv.head[3]);
    }
    Ctx().probe_bound_hashes += vertex_recorded;
    // Its depth buffer there (a 32-bit float depth aspect).
    bool depth = false;
    if (const auto* z = targets.depth; z && z->image && z->info.props.is_depth &&
        z->info.num_bits == 32 && z->image->Desc().width >= at[0] + 16 &&
        z->image->Desc().height >= rows[0] + 16) {
        Ctx().stream.cmd.copyImageToBuffer(
            vk::Image{Handle<VkImage_T>(z->image->NativeHandle())}, vk::ImageLayout::eGeneral,
            vk::Buffer{Handle<VkBuffer_T>(buffer->NativeHandle())},
            vk::BufferImageCopy{.bufferOffset = block * 2 + 1024 + 4096 + 1024,
                                .imageSubresource{.aspectMask = vk::ImageAspectFlagBits::eDepth,
                                                  .mipLevel = 0,
                                                  .baseArrayLayer = 0,
                                                  .layerCount = 1},
                                .imageOffset = {s32(at[0]), s32(rows[0]), 0},
                                .imageExtent = {16, 16, 1}});
        depth = true;
    }
    GlobalBarrier();
    draw_probes.push_back({std::move(buffer), r.scheduler.CurrentTick() + 1, frame, probe_draw++,
                           sampled->info.guest_address, sampled->info.size.width,
                           sampled->info.size.height, target.info.guest_address,
                           target.info.size.width, target.info.size.height, bits, rows,
                           std::move(probe_bound), Ctx().probe_bound_hashes, extra, lengths,
                           texture_bytes, vertex_lengths, depth});
}

void NativeRenderer::StripDraw(const Targets& targets) {
    if (strip_frame == frame && targets.colors[0]) {
        Native::LockTime::FreeTakeAt(Native::LockTime::PointProbe); // FEAT-SGT-079 (free21)
        StripImage(*targets.colors[0], false);
    }
}

void NativeRenderer::StripDispatch(const DrawBindings& b) {
    if (strip_frame != frame) {
        return;
    }
    for (const auto* stored : b.stored) {
        if (stored) {
            StripImage(*stored, true);
        }
    }
}

void NativeRenderer::StripImage(const Native::ImageEntry& target, bool dispatch) {
    // DIAG-173 (diagnosis, SHADGT_PROBE_STRIP=<y> SHADGT_PROBE_TARGET=<hex address>; armed for one
    // frame by a file named probe.now next to the user folder): after every draw into that
    // target (and dispatch storing to it), rows y..y+7 of it are read back, so each pixel of the
    // strip has its history (which draw wrote it last, and what it wrote). Written with the
    // frame's screenshot to user\log\strip_<frame>.bin/.txt. SHADGT_PROBE_TARGET=1: every
    // picture of at least 1280x720; =2: of at least 640x360 (y scaled to its height, as a
    // 1080-line picture's).
    static const u32 strip_y = [] {
        const char* env = Common::DiagEnv("SHADGT_PROBE_STRIP");
        return env && *env ? u32(std::atoi(env)) : ~0u;
    }();
    static const VAddr strip_target = [] {
        const char* env = Common::DiagEnv("SHADGT_PROBE_TARGET");
        return env && *env ? VAddr(std::strtoull(env, nullptr, 16)) : VAddr{0};
    }();
    if (strip_y == ~0u || strip_frame != frame || !target.image || target.info.props.is_depth) {
        return;
    }
    const auto& desc = target.image->Desc();
    // =3: every picture at least 8 rows tall.
    const u32 min_width = strip_target == 1 ? 1280 : strip_target == 2 ? 640 : 1;
    const u32 min_height = strip_target == 1 ? 720 : strip_target == 2 ? 360 : 8;
    if (strip_target > 3 ? target.info.guest_address != strip_target
                         : (desc.width < min_width || desc.height < min_height)) {
        return;
    }
    const u32 bits = target.info.num_bits;
    const u32 y = strip_target <= 3
                      ? std::min<u32>(u32(u64(strip_y) * desc.height / 1080), desc.height - 8)
                      : strip_y;
    if (bits % 8 != 0 || bits == 0 || bits > 128 || target.info.props.is_block ||
        desc.height < y + 8) {
        return;
    }
    const u64 bytes = u64(desc.width) * 8 * (bits / 8);
    auto buffer = device->CreateBuffer({.size = bytes,
                                        .usage = Native::Rhi::BufferUsageStorage |
                                                 Native::Rhi::BufferUsageTransferDst,
                                        .memory = Native::Rhi::MemoryKind::Readback,
                                        .name = "strip probe"});
    if (!buffer || !buffer->Mapped()) {
        return;
    }
    Begin();
    GlobalBarrier();
    Ctx().stream.cmd.copyImageToBuffer(
        vk::Image{Handle<VkImage_T>(target.image->NativeHandle())}, vk::ImageLayout::eGeneral,
        vk::Buffer{Handle<VkBuffer_T>(buffer->NativeHandle())},
        vk::BufferImageCopy{.bufferOffset = 0,
                            .imageSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor,
                                              .mipLevel = 0,
                                              .baseArrayLayer = 0,
                                              .layerCount = 1},
                            .imageOffset = {0, s32(y), 0},
                            .imageExtent = {desc.width, 8, 1}});
    GlobalBarrier();
    strip_probes.push_back({std::move(buffer), r.scheduler.CurrentTick() + 1,
                            u32(strip_probes.size()),
                            fmt::format(" @{:#x}:{}x{}b{}:{} y{}{}", target.info.guest_address,
                                        desc.width, desc.height, bits,
                                        vk::to_string(static_cast<vk::Format>(desc.format)), y,
                                        dispatch ? " cs" : "") +
                                strip_what});
}

void NativeRenderer::StripFrameEnd() {
    // DIAG-173: arming (probe.now, checked every 30 flips) and writing out.
    static u32 checks = 0;
    if (strip_frame == ~u64{0} && ++checks % 30 == 0) {
        std::error_code error;
        const auto trigger =
            Common::FS::GetUserPath(Common::FS::PathType::UserDir).parent_path() / "probe.now";
        if (std::filesystem::remove(trigger, error)) {
            strip_frame = frame; // the frame recorded from now on (FindDisplay counted it)
            strip_screenshot = true;
            LOG_WARNING(Render_Vulkan, "DIAG-173: strip of frame {}", strip_frame);
        }
        return;
    }
    if (strip_frame == ~u64{0}) {
        return;
    }
    if (strip_screenshot && frame == strip_frame + 1) {
        // This flip shows the frame the strips were taken of.
        VideoCore::RequestScreenshot(VideoCore::ScreenshotRequest::GameOnly);
        strip_screenshot = false;
    }
    const u64 done = r.scheduler.GetWorkSemaphore()->KnownGpuTick();
    if (frame <= strip_frame + 1 || strip_probes.empty() || strip_probes.back().tick > done) {
        if (frame > strip_frame + 600) {
            strip_probes.clear(); // never finished
            strip_frame = ~u64{0};
        }
        return;
    }
    const auto dir = Common::FS::GetUserPath(Common::FS::PathType::LogDir);
    const auto base = fmt::format("strip_{}", strip_frame);
    std::string index;
    if (std::FILE* file = std::fopen((dir / (base + ".bin")).string().c_str(), "wb")) {
        for (const auto& strip : strip_probes) {
            std::fwrite(strip.buffer->Mapped(), 1, strip.buffer->Size(), file);
            index += fmt::format("{}{}\n", strip.draw, strip.what);
        }
        std::fclose(file);
    }
    if (std::FILE* file = std::fopen((dir / (base + ".txt")).string().c_str(), "w")) {
        std::fwrite(index.data(), 1, index.size(), file);
        std::fclose(file);
    }
    LOG_WARNING(Render_Vulkan, "DIAG-173: {} strips of frame {} written to {}", strip_probes.size(),
                strip_frame, (dir / base).string());
    strip_probes.clear();
    strip_frame = ~u64{0};
}

void NativeRenderer::ProbeDispatch(const Shader::Info& stage, const DrawBindings& b,
                                   bool after) {
    // DIAG-175 (diagnosis, SHADGT_PROBE_DISPATCH=<hex program hash>|all,
    // SHADGT_PROBE_DISPATCH_TARGET=<hex address>): for those dispatches, texel (0,0) of the image
    // it stores to before and after it (mip 0: every layer; mips 1-7: the first 8 layers), the
    // center texel of the first 6 layers of every mip of the first 2 images it samples, and its
    // flattened user data, logged once the GPU ran it.
    static const char* program_env = Common::DiagEnv("SHADGT_PROBE_DISPATCH");
    static const bool any_program = program_env && std::string_view{program_env} == "all";
    static const u64 program =
        program_env && *program_env ? u64(std::strtoull(program_env, nullptr, 16)) : u64{0};
    static const VAddr only = [] {
        const char* env = Common::DiagEnv("SHADGT_PROBE_DISPATCH_TARGET");
        return env && *env ? VAddr(std::strtoull(env, nullptr, 16)) : VAddr{0};
    }();
    if ((!any_program && (program == 0 || stage.pgm_hash != program)) || b.stored.empty() ||
        dispatch_probes.size() >= 64) {
        return;
    }
    const auto* entry = b.stored[0];
    if (!entry || !entry->image || entry->info.num_bits != 32 || entry->info.props.is_depth ||
        (only && entry->info.guest_address != only)) {
        return;
    }
    const u32 layers = std::max<u32>(entry->image->Desc().layers, 1);
    const u32 mips = std::min<u32>(std::max<u32>(entry->image->Desc().mips, 1), 8);
    const u32 few = std::min<u32>(layers, 8);
    const u64 section = (u64(layers) + u64(mips - 1) * few) * 4;
    const auto copy_texels = [&](const Native::ImageEntry& image, u64 offset, u32 mip,
                                 u32 count, bool center) {
        const auto& desc = image.image->Desc();
        Ctx().stream.cmd.copyImageToBuffer(
            vk::Image{Handle<VkImage_T>(image.image->NativeHandle())}, vk::ImageLayout::eGeneral,
            vk::Buffer{Handle<VkBuffer_T>(dispatch_probes.back().buffer->NativeHandle())},
            vk::BufferImageCopy{
                .bufferOffset = offset,
                .imageSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor,
                                  .mipLevel = mip,
                                  .baseArrayLayer = 0,
                                  .layerCount = count},
                .imageOffset = {center ? s32(std::max<u32>(desc.width >> mip, 1) / 2) : 0,
                                center ? s32(std::max<u32>(desc.height >> mip, 1) / 2) : 0, 0},
                .imageExtent = {1, 1, 1}});
    };
    if (!after) {
        auto buffer = device->CreateBuffer({.size = section * 2 + 2 * 8 * 6 * 4,
                                            .usage = Native::Rhi::BufferUsageStorage |
                                                     Native::Rhi::BufferUsageTransferDst,
                                            .memory = Native::Rhi::MemoryKind::Readback,
                                            .name = "dispatch probe"});
        if (!buffer || !buffer->Mapped()) {
            return;
        }
        std::memset(buffer->Mapped(), 0xee, buffer->Size());
        std::string what = fmt::format("program {:#x} dims {}x{}x{} flat",
                                       stage.pgm_hash, r.liverpool->DrawCsRegs().dim_x,
                                       r.liverpool->DrawCsRegs().dim_y,
                                       r.liverpool->DrawCsRegs().dim_z);
        for (size_t i = 0; i < stage.flattened_ud_buf.size() && i < 48; ++i) {
            what += fmt::format(" {:x}", stage.flattened_ud_buf[i]);
        }
        dispatch_probes.push_back({std::move(buffer), 0, layers, mips,
                                   entry->info.guest_address, std::move(what)});
        GlobalBarrier();
        auto& text = dispatch_probes.back().what;
        text += " | sampled";
        for (size_t i = 0; i < b.sampled.size() && i < 2; ++i) {
            const auto* sampled = b.sampled[i];
            if (!sampled || !sampled->image) {
                text += " null";
                continue;
            }
            const auto& desc = sampled->image->Desc();
            text += fmt::format(" {:#x}:{}x{}l{}m{}b{}{}{} v{}", sampled->info.guest_address,
                                desc.width, desc.height, desc.layers, desc.mips,
                                sampled->info.num_bits, sampled->from_cpu ? "t" : "",
                                sampled == entry ? "=stored" : "",
                                sampled->write_version.load());
            if (sampled->info.num_bits != 32 || sampled->info.props.is_depth) {
                continue;
            }
            for (u32 mip = 0; mip < std::min<u32>(std::max<u32>(desc.mips, 1), 8); ++mip) {
                copy_texels(*sampled, section * 2 + (i * 8 + mip) * 24, mip,
                            std::min<u32>(std::max<u32>(desc.layers, 1), 6), true);
            }
        }
    } else if (dispatch_probes.empty() || dispatch_probes.back().tick != 0 ||
               dispatch_probes.back().address != entry->info.guest_address) {
        return;
    }
    GlobalBarrier();
    const u64 base = after ? section : 0;
    copy_texels(*entry, base, 0, layers, false);
    for (u32 mip = 1; mip < mips; ++mip) {
        copy_texels(*entry, base + (u64(layers) + u64(mip - 1) * few) * 4, mip, few, false);
    }
    GlobalBarrier();
    if (after) {
        dispatch_probes.back().tick = r.scheduler.CurrentTick() + 1;
    }
}

void NativeRenderer::ReadDispatchProbes() {
    const u64 done = r.scheduler.GetWorkSemaphore()->KnownGpuTick();
    for (auto it = dispatch_probes.begin(); it != dispatch_probes.end();) {
        if (it->tick == 0 || it->tick > done) {
            ++it;
            continue;
        }
        it->buffer->Invalidate();
        const u32* words = reinterpret_cast<const u32*>(it->buffer->Mapped());
        const u32 few = std::min<u32>(it->layers, 8);
        const u64 count_per = u64(it->layers) + u64(it->mips - 1) * few;
        std::string changed, nonzero;
        u32 total = 0;
        for (u32 mip = 0; mip < it->mips; ++mip) {
            const u32 n = mip == 0 ? it->layers : few;
            const u64 at = mip == 0 ? 0 : u64(it->layers) + u64(mip - 1) * few;
            u32 count = 0, nz = 0;
            for (u32 l = 0; l < n; ++l) {
                const u32 before = words[at + l];
                const u32 now = words[count_per + at + l];
                nz += now != 0;
                if (before != now) {
                    if (++total <= 10) {
                        changed += fmt::format(" m{}l{}:{:x}->{:x}", mip, l, before, now);
                    }
                    ++count;
                }
            }
            nonzero += fmt::format(" m{}:{}/{}{}", mip, nz, n,
                                   count ? fmt::format("(+{})", count) : std::string{});
        }
        std::string sampled;
        for (u32 i = 0; i < 2; ++i) {
            sampled += " /";
            for (u32 mip = 0; mip < 8; ++mip) {
                const u32* texels = words + count_per * 2 + (i * 8 + mip) * 6;
                if (texels[0] == 0xeeeeeeee) {
                    break;
                }
                u32 nz = 0;
                for (u32 l = 0; l < 6; ++l) {
                    nz += texels[l] != 0 && texels[l] != 0xeeeeeeee;
                }
                sampled += fmt::format(" m{}:{}", mip, nz);
            }
        }
        LOG_WARNING(Render_Vulkan, "DIAG-175: dispatch into {:#x} ({} layers, {} mips): {} "
                    "changed{} | non-zero after{} | sampled non-zero{} | {}", it->address,
                    it->layers, it->mips, total, changed, nonzero, sampled, it->what);
        it = dispatch_probes.erase(it);
    }
}

void NativeRenderer::ProbeRefresh(const Native::ImageEntry& texture, const std::string& what) {
    static const std::pair<u32, u32> size = [] {
        std::pair<u32, u32> wh{};
        if (const char* env = Common::DiagEnv("SHADGT_DIAG_REFRESH_READ"); env && *env) {
            std::sscanf(env, "%ux%u", &wh.first, &wh.second);
        }
        return wh;
    }();
    if (size.first == 0 || texture.info.size.width != size.first ||
        texture.info.size.height != size.second || texture.info.num_bits != 32 ||
        refresh_probes.size() >= 64) {
        return;
    }
    const u64 bytes = u64(size.first) * size.second * 4;
    auto buffer = device->CreateBuffer({.size = bytes,
                                        .usage = Native::Rhi::BufferUsageStorage |
                                                 Native::Rhi::BufferUsageTransferDst,
                                        .memory = Native::Rhi::MemoryKind::Readback,
                                        .name = "refresh probe"});
    if (!buffer || !buffer->Mapped()) {
        return;
    }
    GlobalBarrier();
    Ctx().stream.cmd.copyImageToBuffer(
        vk::Image{Handle<VkImage_T>(texture.image->NativeHandle())}, vk::ImageLayout::eGeneral,
        vk::Buffer{Handle<VkBuffer_T>(buffer->NativeHandle())},
        vk::BufferImageCopy{.bufferOffset = 0,
                            .imageSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor,
                                              .mipLevel = 0,
                                              .baseArrayLayer = 0,
                                              .layerCount = 1},
                            .imageOffset = {0, 0, 0},
                            .imageExtent = {size.first, size.second, 1}});
    GlobalBarrier();
    refresh_probes.push_back({std::move(buffer), r.scheduler.CurrentTick() + 1, frame,
                              fmt::format("{:#x} {}x{} {} <-{}", texture.info.guest_address,
                                          size.first, size.second,
                                          vk::to_string(texture.info.pixel_format), what)});
}

void NativeRenderer::CompareRegion(VAddr base, u64 size, u32 stride, vk::Buffer buffer,
                                   u64 offset, u64 program, bool always) {
    // DIAG-211 (diagnosis, SHADGT_DIAG_REGION_COMPARE=1 with SHADGT_WATCH_SHADERS): each distinct
    // region buffer a watched shader reads (up to 24 a frame), copied from the region right
    // where the draw reads it, compared with guest memory as it was when the draw was recorded.
    static const bool on = Common::DiagEnv("SHADGT_DIAG_REGION_COMPARE") != nullptr;
    // SHADGT_DIAG_REGION_COMPARE=4: indirect arguments only (nothing else queued to crowd them out).
    static const bool args_only = [] {
        const char* env = Common::DiagEnv("SHADGT_DIAG_REGION_COMPARE");
        return env && env[0] == '4';
    }();
    if (!on || size == 0 || size > 512_KB || (args_only && !always) ||
        region_compares.size() >= (always ? 2048u : 256u)) {
        return;
    }
    static u64 seen_frame = ~u64{0};
    static std::vector<VAddr> seen;
    if (seen_frame != frame) {
        seen_frame = frame;
        seen.clear();
    }
    // SHADGT_DIAG_REGION_COMPARE=3: every 10th frame, records of 144 bytes (GT7's crowd
    // instances) are copied at every draw that reads them, each compared with the frame's first.
    static const bool every_draw = [] {
        const char* env = Common::DiagEnv("SHADGT_DIAG_REGION_COMPARE");
        return env && env[0] == '3';
    }();
    const bool every = every_draw && stride == 144 && frame % 10 == 0;
    if (!always && !every &&
        (seen.size() >= 24 || std::ranges::find(seen, base) != seen.end())) {
        return;
    }
    if (!always && !every) {
        seen.push_back(base);
    }
    std::vector<u8> cpu(size);
    if (!Core::RytyMemory::GuardedCopy(cpu.data(), reinterpret_cast<const void*>(base), size)) {
        return;
    }
    auto readback = device->CreateBuffer({.size = size,
                                          .usage = Native::Rhi::BufferUsageStorage |
                                                   Native::Rhi::BufferUsageTransferDst,
                                          .memory = Native::Rhi::MemoryKind::Readback,
                                          .name = "region compare"});
    if (!readback || !readback->Mapped()) {
        return;
    }
    Begin();
    GlobalBarrier(); // the region's copy-ins are done
    Ctx().stream.cmd.copyBuffer(buffer, vk::Buffer{Handle<VkBuffer_T>(readback->NativeHandle())},
                          vk::BufferCopy{.srcOffset = offset, .dstOffset = 0, .size = size});
    GlobalBarrier();
    // Per page: frames since the CPU last wrote it (FIX-194's cpu_pages), '-' if not known.
    std::string pages;
    if (Region* region = RegionOver(base, size)) {
        for (VAddr page = Common::AlignDown(base, 4096); page < base + size; page += 4096) {
            const auto it = region->cpu_pages->find(page);
            pages += it == region->cpu_pages->end() ? std::string{" -"}
                                                   : fmt::format(" {}", frame - it->second);
        }
    }
    region_compares.push_back({std::move(readback), r.scheduler.CurrentTick() + 1, frame, base,
                               size, std::max<u32>(stride, 16), std::move(cpu),
                               fmt::format("program {:#x}, pages since CPU write:{}", program,
                                           pages),
                               always});
}

void NativeRenderer::CaptureImage(const Native::ImageEntry& entry, u64 at_frame,
                                  const std::string& what) {
    // DIAG-212 (diagnosis): mip 0 layer 0 of a 32-bit picture, copied where the work stands now.
    if (!entry.image || entry.info.num_bits != 32 || captures.size() >= 12) {
        return;
    }
    const auto& desc = entry.image->Desc();
    const u64 bytes = u64(desc.width) * desc.height * 4;
    auto buffer = device->CreateBuffer({.size = bytes,
                                        .usage = Native::Rhi::BufferUsageStorage |
                                                 Native::Rhi::BufferUsageTransferDst,
                                        .memory = Native::Rhi::MemoryKind::Readback,
                                        .name = "frame capture"});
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
                            .imageOffset = {0, 0, 0},
                            .imageExtent = {desc.width, desc.height, 1}});
    GlobalBarrier();
    captures.push_back({std::move(buffer), r.scheduler.CurrentTick() + 1, at_frame, what,
                        u32(desc.width), u32(desc.height), static_cast<u32>(desc.format)});
}

void NativeRenderer::WriteCaptures() {
    const u64 done = r.scheduler.GetWorkSemaphore()->KnownGpuTick();
    for (auto it = captures.begin(); it != captures.end();) {
        if (it->tick > done) {
            ++it;
            continue;
        }
        it->buffer->Invalidate();
        const auto path = Common::FS::GetUserPath(Common::FS::PathType::LogDir) /
                          fmt::format("cap_{}_{}_{}x{}_{}.bin", it->frame, it->what, it->width,
                                      it->height,
                                      vk::to_string(static_cast<vk::Format>(it->format)));
        if (std::FILE* file = std::fopen(path.string().c_str(), "wb")) {
            std::fwrite(it->buffer->Mapped(), 1, it->buffer->Size(), file);
            std::fclose(file);
        }
        LOG_WARNING(Render_Vulkan, "DIAG-212: frame {} {} written to {}", it->frame, it->what,
                    path.string());
        it = captures.erase(it);
    }
}

namespace {
// DIAG-237 (diagnosis): flattened dwords of hull shaders as copied when the draw was recorded.
struct StaleFlat {
    u64 program;
    u64 frame;
    std::vector<std::pair<VAddr, u32>> words;
};
std::vector<StaleFlat> g_stale_flats;
} // namespace

void NativeRenderer::NoteStaleFlats(const Shader::Info& stage) {
    // DIAG-237 (diagnosis, SHADGT_DIAG_STALE_FLATS=1): at the end of the frame, whether guest memory
    // still holds what hull shaders' flattened constants were copied from when recorded. Called
    // only while the switch is on (g_note_stale_flats, diagnostics builds).
    if (stage.sw_stage != Shader::SwStage::TessellationControl || g_stale_flats.size() >= 64) {
        return;
    }
    const auto& src = stage.flattened_ud_src;
    const auto& flat = stage.flattened_ud_buf;
    StaleFlat note{stage.pgm_hash, frame, {}};
    for (size_t i = 0; i < src.size() && i < flat.size(); ++i) {
        if (src[i] != 0) {
            note.words.emplace_back(src[i], flat[i]);
        }
    }
    g_stale_flats.push_back(std::move(note));
}

void NativeRenderer::CheckStaleFlats() {
    static u32 logged = 0;
    for (const auto& note : g_stale_flats) {
        u32 changed = 0;
        std::string first;
        for (const auto& [address, value] : note.words) {
            u32 now = 0;
            if (Core::RytyMemory::GuardedCopy(&now, reinterpret_cast<const void*>(address), 4) &&
                now != value) {
                if (changed < 6) {
                    first += fmt::format(" {:#x}:{:08x}->{:08x}", address, value, now);
                }
                ++changed;
            }
        }
        if (logged < 300 && (changed != 0 || logged % 50 == 0)) {
            ++logged;
            LOG_WARNING(Render_Vulkan, "DIAG-237: frame {} hs {:#x}: {} of {} flattened dwords "
                        "changed in memory since recorded{}",
                        note.frame, note.program, changed, note.words.size(), first);
        }
    }
    g_stale_flats.clear();
}

void NativeRenderer::CompareFlatSources(const Shader::Info& stage) {
    // DIAG-211 (diagnosis, SHADGT_DIAG_REGION_COMPARE=1 with SHADGT_WATCH_SHADERS): every 10th
    // frame, each run of flattened dwords read from inside a region, as the region holds it right
    // where the draw runs, against the dwords the CPU walk copied.
    static const bool on = [] {
        const char* env = Common::DiagEnv("SHADGT_DIAG_REGION_COMPARE");
        return env != nullptr && env[0] != '4';
    }();
    const auto& src = stage.flattened_ud_src;
    const auto& flat = stage.flattened_ud_buf;
    if (!on || frame % 10 != 0 || src.size() != flat.size()) {
        return;
    }
    for (size_t i = 0; i < src.size() && region_compares.size() < 256;) {
        size_t j = i + 1;
        while (j < src.size() && src[j] != 0 && src[j] == src[j - 1] + 4) {
            ++j;
        }
        const VAddr at = src[i];
        const u64 bytes = u64(j - i) * 4;
        Region* region = at != 0 ? RegionOver(at, bytes) : nullptr;
        if (region && at >= region->begin && at + bytes <= region->end) {
            auto readback = device->CreateBuffer({.size = bytes,
                                                  .usage = Native::Rhi::BufferUsageStorage |
                                                           Native::Rhi::BufferUsageTransferDst,
                                                  .memory = Native::Rhi::MemoryKind::Readback,
                                                  .name = "flat compare"});
            if (readback && readback->Mapped()) {
                Begin();
                GlobalBarrier();
                Ctx().stream.cmd.copyBuffer(
                    vk::Buffer{Handle<VkBuffer_T>(region->buffer->NativeHandle())},
                    vk::Buffer{Handle<VkBuffer_T>(readback->NativeHandle())},
                    vk::BufferCopy{.srcOffset = at - region->begin, .dstOffset = 0, .size = bytes});
                GlobalBarrier();
                std::vector<u8> walked(bytes);
                std::memcpy(walked.data(), flat.data() + i, bytes);
                region_compares.push_back(
                    {std::move(readback), r.scheduler.CurrentTick() + 1, frame, at, bytes, 4,
                     std::move(walked),
                     fmt::format("flat dwords {}..{} of program {:#x} (walked, not memory)", i,
                                 j - 1, stage.pgm_hash)});
            }
        }
        i = j;
    }
}

void NativeRenderer::ReadRegionCompares() {
    const u64 done = r.scheduler.GetWorkSemaphore()->KnownGpuTick();
    static u64 same = 0, differ = 0;
    for (auto it = region_compares.begin(); it != region_compares.end();) {
        if (it->tick > done) {
            ++it;
            continue;
        }
        it->buffer->Invalidate();
        const u8* gpu = static_cast<const u8*>(it->buffer->Mapped());
        const u64 records = it->size / it->stride;
        u64 bad = 0;
        s64 first = -1;
        for (u64 i = 0; i < records; ++i) {
            if (std::memcmp(gpu + i * it->stride, it->cpu.data() + i * it->stride, it->stride) != 0) {
                bad += 1;
                first = first < 0 ? s64(i) : first;
            }
        }
        if (it->always) {
            // Indirect arguments: each draw's (index count, instances, first index, base vertex,
            // first instance) as the GPU read them, '*' where guest memory held other words.
            std::string draws;
            for (u64 i = 0; i < std::min<u64>(records, 16); ++i) {
                std::array<u32, 5> g{}, c{};
                const u64 at = i * it->stride;
                const u64 n = std::min<u64>(20, it->size - at);
                std::memcpy(g.data(), gpu + at, n);
                std::memcpy(c.data(), it->cpu.data() + at, n);
                draws += fmt::format(" [{} {} {} {} {}{}]", g[0], g[1], g[2], g[3], g[4],
                                     g == c ? "" : "*");
            }
            LOG_WARNING(Render_Vulkan, "DIAG-211: frame {} arguments {:#x} ({} draws, {} differ "
                        "from memory):{}; {}", it->frame, it->address, records, bad, draws,
                        it->what);
            it = region_compares.erase(it);
            continue;
        }
        // SHADGT_DIAG_REGION_COMPARE=3: each later read of the frame against its first one.
        static const bool every_draw = [] {
            const char* env = Common::DiagEnv("SHADGT_DIAG_REGION_COMPARE");
            return env && env[0] == '3';
        }();
        if (every_draw && it->stride == 144 && it->frame % 10 == 0) {
            static std::map<std::pair<u64, VAddr>, std::pair<std::vector<u8>, u32>> firsts;
            auto [first_read, inserted] =
                firsts.try_emplace({it->frame, it->address}, std::vector<u8>{}, 0u);
            ++first_read->second.second;
            if (inserted) {
                first_read->second.first.assign(gpu, gpu + it->size);
            } else if (first_read->second.first.size() == it->size) {
                const u8* base_bytes = first_read->second.first.data();
                u64 moved = 0;
                std::string text;
                for (u64 i = 0; i < records; ++i) {
                    if (std::memcmp(gpu + i * 144, base_bytes + i * 144, 144) == 0) {
                        continue;
                    }
                    if (++moved <= 3) {
                        text += fmt::format(" rec {}:", i);
                        u32 listed = 0;
                        for (u64 d = 0; d < 36 && listed < 6; ++d) {
                            u32 now, then;
                            std::memcpy(&now, gpu + i * 144 + d * 4, 4);
                            std::memcpy(&then, base_bytes + i * 144 + d * 4, 4);
                            if (now != then) {
                                ++listed;
                                text += fmt::format(" d{} {:08x}->{:08x}", d, then, now);
                            }
                        }
                    }
                }
                if (moved != 0) {
                    LOG_WARNING(Render_Vulkan, "DIAG-211: frame {} {:#x} read {} of the frame: {} of "
                                "{} records differ from its first read:{}", it->frame,
                                it->address, first_read->second.second, moved, records, text);
                }
            }
            while (firsts.size() > 64) {
                firsts.erase(firsts.begin());
            }
        }
        // SHADGT_DIAG_REGION_COMPARE=2: records of 144 bytes (GT7's crowd instances) as the GPU
        // read them, every 10th frame: dwords 33 and 34 (the SH probe index) and a short hash.
        static const bool dump_records = [] {
            const char* env = Common::DiagEnv("SHADGT_DIAG_REGION_COMPARE");
            return env && env[0] == '2';
        }();
        if (dump_records && it->stride == 144 && it->frame % 10 == 0) {
            std::string text;
            for (u64 i = 0; i < records; ++i) {
                u32 d33, d34;
                std::memcpy(&d33, gpu + i * 144 + 33 * 4, 4);
                std::memcpy(&d34, gpu + i * 144 + 34 * 4, 4);
                text += fmt::format(" {:x},{:x},{:04x}", d33, d34,
                                    u32(XXH3_64bits(gpu + i * 144, 128) & 0xffff));
            }
            LOG_WARNING(Render_Vulkan, "DIAG-211: frame {} records {:#x} ({}):{}", it->frame,
                        it->address, records, text);
        }
        if (bad == 0) {
            ++same;
        } else {
            ++differ;
            // Which dwords of the first differing records differ, region against memory.
            std::string dwords;
            u32 shown = 0;
            for (u64 i = u64(first); i < records && shown < 3; ++i) {
                const u64 base_at = i * it->stride;
                if (std::memcmp(gpu + base_at, it->cpu.data() + base_at, it->stride) == 0) {
                    continue;
                }
                ++shown;
                dwords += fmt::format(" rec {}:", i);
                u32 listed = 0;
                for (u64 d = 0; d < it->stride / 4 && listed < 8; ++d) {
                    u32 g, c;
                    std::memcpy(&g, gpu + base_at + d * 4, 4);
                    std::memcpy(&c, it->cpu.data() + base_at + d * 4, 4);
                    if (g != c) {
                        ++listed;
                        dwords += fmt::format(" d{} {:08x}/{:08x}", d, g, c);
                    }
                }
            }
            LOG_WARNING(Render_Vulkan, "DIAG-211: frame {} {:#x} differing dwords (region/memory):{}",
                        it->frame, it->address, dwords);
            const u64 at = u64(first) * it->stride;
            const auto words = [&](const u8* bytes) {
                std::array<u32, 4> w{};
                std::memcpy(w.data(), bytes + at, std::min<u64>(16, it->size - at));
                return fmt::format("{:08x} {:08x} {:08x} {:08x}", w[0], w[1], w[2], w[3]);
            };
            LOG_WARNING(Render_Vulkan, "DIAG-211: frame {} {:#x}+{:#x} stride {}: {} of {} records "
                        "differ, first {} (region {} | memory {}); {}; so far {} buffers same, {} "
                        "differ", it->frame, it->address, it->size, it->stride, bad, records,
                        first, words(gpu), words(it->cpu.data()), it->what, same, differ);
        }
        it = region_compares.erase(it);
    }
}

void NativeRenderer::ReadRefreshProbes() {
    const u64 done = r.scheduler.GetWorkSemaphore()->KnownGpuTick();
    for (auto it = refresh_probes.begin(); it != refresh_probes.end();) {
        if (it->tick > done) {
            ++it;
            continue;
        }
        it->buffer->Invalidate();
        const u64 count = it->buffer->Size() / 4;
        const float* values = reinterpret_cast<const float*>(it->buffer->Mapped());
        u64 non_finite = 0, huge = 0, zero = 0;
        float lo = std::numeric_limits<float>::max(), hi = 0.0f;
        for (u64 i = 0; i < count; ++i) {
            const float v = values[i];
            if (!std::isfinite(v)) {
                ++non_finite;
                continue;
            }
            huge += std::abs(v) > 1e6f;
            zero += v == 0.0f;
            lo = std::min(lo, v);
            hi = std::max(hi, v);
        }
        if (it->what.starts_with("vertex floats")) {
            // DIAG-208: as floats, 4 to a group.
            std::string text;
            for (u64 i = 0; i < std::min<u64>(count, 512); ++i) {
                text += fmt::format("{}{:g}", i % 4 == 0 ? " |" : " ", values[i]);
            }
            LOG_WARNING(Render_Vulkan, "DIAG-208: frame {} {}:{}", it->frame, it->what, text);
            it = refresh_probes.erase(it);
            continue;
        }
        if (it->what.starts_with("region words")) {
            const u32* words = reinterpret_cast<const u32*>(values);
            std::string text;
            for (u64 i = 0; i < std::min<u64>(it->buffer->Size() / 4, 8); ++i) {
                text += fmt::format(" {:08x}", words[i]);
            }
            LOG_WARNING(Render_Vulkan, "DIAG-187: frame {} {}:{}", it->frame, it->what, text);
            it = refresh_probes.erase(it);
            continue;
        }
        if (it->what.starts_with("GPU picture")) {
            const u16* halves = reinterpret_cast<const u16*>(values);
            std::string text;
            for (u64 i = 0; i < std::min<u64>(it->buffer->Size() / 2, 16); ++i) {
                text += fmt::format(" {:04x}", halves[i]);
            }
            LOG_WARNING(Render_Vulkan, "DIAG-184: frame {} {}: halves{}", it->frame, it->what, text);
            it = refresh_probes.erase(it);
            continue;
        }
        static u32 logged = 0;
        if (++logged <= 400 || huge != 0 || non_finite != 0) {
            LOG_WARNING(Render_Vulkan, "DIAG-179: frame {} {}: min {} max {}, {} huge, {} Inf/NaN, "
                        "{} zero of {}; first {:08x} {:08x} {:08x} {:08x}", it->frame, it->what, lo,
                        hi, huge, non_finite, zero, count,
                        reinterpret_cast<const u32*>(values)[0],
                        reinterpret_cast<const u32*>(values)[1],
                        reinterpret_cast<const u32*>(values)[2],
                        reinterpret_cast<const u32*>(values)[3]);
        }
        it = refresh_probes.erase(it);
    }
}

void NativeRenderer::ProbeVolume() {
    static const VAddr address = [] {
        const char* env = Common::DiagEnv("SHADGT_DIAG_VOLUME");
        return env && *env ? VAddr(std::strtoull(env, nullptr, 16)) : VAddr{0};
    }();
    if (address == 0) {
        return;
    }
    if (volume_probe && volume_tick != 0 &&
        volume_tick <= r.scheduler.GetWorkSemaphore()->KnownGpuTick()) {
        volume_probe->Invalidate();
        const u16* halves = reinterpret_cast<const u16*>(volume_probe->Mapped());
        const auto to_float = [](u16 h) {
            const u32 e = (h >> 10) & 0x1f, m = h & 0x3ff;
            const float v = e == 0 ? std::ldexp(float(m), -24)
                                   : std::ldexp(1.0f + float(m) / 1024.0f, int(e) - 15);
            return (h & 0x8000) ? -v : v;
        };
        std::string text;
        u64 bad_total = 0;
        for (u32 z = 0; z < volume_depth; ++z) {
            u32 bad = 0, zero = 0;
            float hi = 0.0f;
            for (u32 i = 0; i < volume_width * volume_height; ++i) {
                const u16* texel = halves + (u64(z) * volume_width * volume_height + i) * 4;
                bool texel_bad = false, texel_zero = true;
                for (u32 c = 0; c < 3; ++c) {
                    const u16 h = texel[c];
                    if (((h >> 10) & 0x1f) == 31) {
                        texel_bad = true;
                        continue;
                    }
                    const float v = std::abs(to_float(h));
                    texel_bad |= v > 64.0f;
                    texel_zero &= v == 0.0f;
                    hi = std::max(hi, v);
                }
                bad += texel_bad;
                zero += texel_zero;
            }
            bad_total += bad;
            if (bad != 0 || z % 16 == 0 || z == volume_depth - 1) {
                text += fmt::format(" z{}:{}bad/{}zero/max{:.2f}", z, bad, zero, hi);
            }
        }
        LOG_WARNING(Render_Vulkan, "DIAG-180: frame {} volume {:#x} {}x{}x{}: {} bad texels;{}",
                    frame, address, volume_width, volume_height, volume_depth, bad_total, text);
        // The whole volume, once, to compare runs (user\log\volume_<frame>.bin).
        static bool written = false;
        if (!written && frame >= 2000) {
            written = true;
            const auto path = Common::FS::GetUserPath(Common::FS::PathType::LogDir) /
                              fmt::format("volume_{}.bin", frame);
            if (std::FILE* file = std::fopen(path.string().c_str(), "wb")) {
                std::fwrite(halves, 1, u64(volume_width) * volume_height * volume_depth * 8, file);
                std::fclose(file);
            }
        }
        volume_tick = 0;
    }
    if (frame % 300 != 0 || volume_tick != 0) {
        return;
    }
    Native::ImageEntry* entry = registry->FindExisting(
        address, [](const Native::ImageEntry& e) { return !e.from_cpu && e.image != nullptr; });
    if (!entry || entry->info.num_bits != 64) {
        return;
    }
    const auto& desc = entry->image->Desc();
    volume_width = desc.width;
    volume_height = desc.height;
    volume_depth = std::max<u32>(desc.depth, 1);
    const u64 bytes = u64(volume_width) * volume_height * volume_depth * 8;
    if (!volume_probe || volume_probe->Size() < bytes) {
        volume_probe = device->CreateBuffer({.size = bytes,
                                             .usage = Native::Rhi::BufferUsageStorage |
                                                      Native::Rhi::BufferUsageTransferDst,
                                             .memory = Native::Rhi::MemoryKind::Readback,
                                             .name = "volume probe"});
    }
    if (!volume_probe || !volume_probe->Mapped()) {
        return;
    }
    Begin();
    GlobalBarrier();
    Ctx().stream.cmd.copyImageToBuffer(
        vk::Image{Handle<VkImage_T>(entry->image->NativeHandle())}, vk::ImageLayout::eGeneral,
        vk::Buffer{Handle<VkBuffer_T>(volume_probe->NativeHandle())},
        vk::BufferImageCopy{.bufferOffset = 0,
                            .imageSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor,
                                              .mipLevel = 0,
                                              .baseArrayLayer = 0,
                                              .layerCount = 1},
                            .imageOffset = {0, 0, 0},
                            .imageExtent = {volume_width, volume_height, volume_depth}});
    GlobalBarrier();
    volume_tick = r.scheduler.CurrentTick() + 1;
}

void NativeRenderer::NoteProgramTextures(u64 program, const DrawBindings& b) {
    static const u64 watched = [] {
        const char* env = Common::DiagEnv("SHADGT_DIAG_PROGRAM_TEXTURES");
        return env && *env ? u64(std::strtoull(env, nullptr, 16)) : u64{0};
    }();
    if (watched == 0 || program != watched) {
        return;
    }
    for (const auto* sampled : b.sampled) {
        if (sampled && sampled->info.guest_size <= 4096 &&
            std::ranges::find(diag_program_textures, sampled) == diag_program_textures.end() &&
            diag_program_textures.size() < 16) {
            diag_program_textures.push_back(const_cast<Native::ImageEntry*>(sampled));
            PrintHistory(sampled->info.guest_address,
                         std::max<u64>(sampled->info.guest_size, 1)); // DIAG-187
            if (const u64 watched_at = HwWatchAddress();
                watched_at >= sampled->info.guest_address &&
                watched_at < sampled->info.guest_address + sampled->info.guest_size) {
                RytyWatchDump(fmt::format("texture {:#x} (frame {})", sampled->info.guest_address,
                                          frame)); // DIAG-193
            }
            // DIAG-195 (diagnosis): the other pictures over its memory, and when they were used.
            registry->ForEachOverlapping(
                sampled->info.guest_address,
                sampled->info.guest_address + std::max<u64>(sampled->info.guest_size, 1),
                [&](Native::ImageEntry& other) {
                    if (&other == sampled) {
                        return;
                    }
                    LOG_WARNING(Render_Vulkan, "DIAG-195: {:#x} 4x4 lies in {} {:#x}+{:#x} {}x{} {} "
                                "mips {} layers {}, made frame {}, last used frame {}",
                                sampled->info.guest_address, other.from_cpu ? "texture" : "target",
                                other.info.guest_address, other.info.guest_size,
                                other.info.size.width, other.info.size.height,
                                vk::to_string(other.info.pixel_format), other.info.resources.levels,
                                other.info.resources.layers, other.made_frame,
                                other.last_use.load());
                });
            LOG_WARNING(Render_Vulkan, "DIAG-192: {:#x}: tile mode {} array mode {} pitch {} "
                        "tiled {} guest size {:#x} mips {} alt tile {}",
                        sampled->info.guest_address, u32(sampled->info.tile_mode),
                        u32(sampled->info.array_mode), sampled->info.pitch,
                        u32(sampled->info.props.is_tiled), sampled->info.guest_size,
                        sampled->info.resources.levels, u32(sampled->info.alt_tile));
            // DIAG-192 (diagnosis): all of its memory, as halves, 32 bytes a line.
            std::array<u16, 16> line{};
            for (u64 at = 0; at < std::min<u64>(sampled->info.guest_size, 1024); at += 32) {
                if (!Core::RytyMemory::GuardedCopy(
                        line.data(),
                        reinterpret_cast<const void*>(sampled->info.guest_address + at), 32)) {
                    break;
                }
                std::string text;
                for (const u16 half : line) {
                    text += fmt::format(" {:04x}", half);
                }
                LOG_WARNING(Render_Vulkan, "DIAG-192: {:#x}+{:03x}:{}", sampled->info.guest_address,
                            at, text);
            }
            LOG_WARNING(Render_Vulkan, "DIAG-184: frame {} program {:#x} samples {} {:#x} {}x{} "
                        "{}; memory {}", frame, program, sampled->from_cpu ? "texture" : "target",
                        sampled->info.guest_address, sampled->info.size.width,
                        sampled->info.size.height, vk::to_string(sampled->info.pixel_format),
                        Native::WatchedBytes(sampled->info.guest_address));
        }
    }
}

void NativeRenderer::NoteHistory(VAddr begin, u64 size, u32 kind, u64 program) {
    if (!WriteHistoryOn()) {
        return;
    }
    constexpr u64 Capacity = 1ull << 22;
    // SHADGT_DIAG_HISTORY_RANGES=<hex address>+<hex size>,...: notes over these are kept from the
    // start too (the ring holds the last few hundred frames).
    const auto& kept_ranges = HistoryRanges();
    std::scoped_lock lock{write_history_mutex};
    if (write_history.empty()) {
        write_history.resize(Capacity);
    }
    write_history[write_history_count++ % Capacity] = {begin, size, frame, program, kind};
    for (const auto& [from, to] : kept_ranges) {
        if (begin < to && begin + std::max<u64>(size, 1) > from && kept_history.size() < 100000) {
            kept_history.push_back({begin, size, frame, program, kind});
            break;
        }
    }
}

const std::vector<std::pair<VAddr, VAddr>>& NativeRenderer::HistoryRanges() {
    static const std::vector<std::pair<VAddr, VAddr>> kept_ranges = [] {
        std::vector<std::pair<VAddr, VAddr>> list;
        const char* env = Common::DiagEnv("SHADGT_DIAG_HISTORY_RANGES");
        for (const char* at = env; at && *at;) {
            char* end = nullptr;
            const VAddr from = std::strtoull(at, &end, 16);
            if (end == at || *end != '+') {
                break;
            }
            at = end + 1;
            const u64 length = std::strtoull(at, &end, 16);
            list.emplace_back(from, from + std::max<u64>(length, 1));
            at = *end == ',' ? end + 1 : end;
        }
        return list;
    }();
    return kept_ranges;
}

void NativeRenderer::WatchHistoryRanges() {
    // DIAG-187: the kept ranges' pages are watched every frame, so every CPU write there faults
    // (and is noted, with where it wrote) from the start.
    if (!WriteHistoryOn()) {
        return;
    }
    for (const auto& [from, to] : HistoryRanges()) {
        if (r.IsMapped(from, to - from)) {
            WatchPages(from, to - from);
        }
    }
    // DIAG-214 (diagnosis): a frame dump also prints the kept ranges' histories.
    static u64 printed_at = 0;
    if (r.FrameDumpCollecting() && frame > printed_at + 30) {
        printed_at = frame;
        for (const auto& [from, to] : HistoryRanges()) {
            PrintHistory(from, to - from);
        }
    }
}

void NativeRenderer::PrintHistory(VAddr begin, u64 size) {
    if (!WriteHistoryOn()) {
        return;
    }
    static constexpr std::array<const char*, 15> kinds{
        "draw into target", "depth target",     "image store",         "storage buffer",
        "fill",             "copy",             "inline write",        "CPU write fault",
        "target written back", "region written back", "region made",   "region dropped",
        "mirror made",      "draw came in for target", "draw came in for depth"};
    std::scoped_lock lock{write_history_mutex};
    u32 kept_lines = 0;
    for (const WriteNote& n : kept_history) {
        if (n.begin < begin + size && n.begin + std::max<u64>(n.size, 1) > begin &&
            kept_lines++ < 200) {
            LOG_WARNING(Render_Vulkan, "DIAG-187:   (from the start) frame {} {} {:#x}+{:#x} "
                        "program {:#x}", n.frame, n.kind < kinds.size() ? kinds[n.kind] : "?",
                        n.begin, n.size, n.program);
        }
    }
    const u64 capacity = write_history.size();
    const u64 kept = std::min<u64>(write_history_count, capacity);
    std::vector<const WriteNote*> hits; // newest first
    for (u64 i = 0; i < kept; ++i) {
        const WriteNote& note = write_history[(write_history_count - 1 - i) % capacity];
        if (note.begin < begin + size && note.begin + std::max<u64>(note.size, 1) > begin) {
            hits.push_back(&note);
        }
    }
    LOG_WARNING(Render_Vulkan, "DIAG-187: frame {} {:#x}+{:#x}: {} of the last {} noted writes "
                "over it (since frame {})", frame, begin, size, hits.size(), kept,
                kept ? write_history[(write_history_count - kept) % capacity].frame : 0);
    for (u64 i = 0; i < hits.size(); ++i) {
        if (i >= 40 && i + 20 < hits.size()) {
            continue; // the newest 40 and the oldest 20
        }
        const WriteNote& n = *hits[i];
        LOG_WARNING(Render_Vulkan, "DIAG-187:   frame {} {} {:#x}+{:#x} program {:#x}", n.frame,
                    n.kind < kinds.size() ? kinds[n.kind] : "?", n.begin, n.size, n.program);
    }
}

void NativeRenderer::NoteProgramTextureWrite(VAddr address, u64 size, const char* kind) {
    if (diag_program_textures.empty() || diag185_lines >= 200) {
        return;
    }
    for (const auto* entry : diag_program_textures) {
        const VAddr begin = entry->info.guest_address;
        const VAddr end = begin + std::max<u64>(entry->info.guest_size, 1);
        if (address < end && address + size > begin) {
            ++diag185_lines;
            LOG_WARNING(Render_Vulkan, "DIAG-185: frame {} {} {:#x}+{:#x} over texture {:#x} "
                        "{}x{} ({}); memory {}", frame, kind, address, size, begin,
                        entry->info.size.width, entry->info.size.height, diag_what,
                        Native::WatchedBytes(begin));
            return;
        }
    }
}

void NativeRenderer::NoteProgramTextureWrites(const Targets* targets, const DrawBindings& b) {
    if (diag_program_textures.empty()) {
        return;
    }
    if (targets) {
        for (const auto* color : targets->colors) {
            if (color) {
                NoteProgramTextureWrite(color->info.guest_address,
                                        std::max<u64>(color->info.guest_size, 1),
                                        "draw into target");
            }
        }
        if (targets->depth) {
            NoteProgramTextureWrite(targets->depth->info.guest_address,
                                    std::max<u64>(targets->depth->info.guest_size, 1),
                                    "depth target");
        }
    }
    for (const auto* stored : b.stored) {
        if (stored) {
            NoteProgramTextureWrite(stored->info.guest_address,
                                    std::max<u64>(stored->info.guest_size, 1), "image store");
        }
    }
    for (const auto& [address, size] : b.gpu_writes) {
        NoteProgramTextureWrite(address, size, "storage buffer");
    }
}

void NativeRenderer::ReportProgramTextures() {
    if (diag_program_textures.empty() || frame % 120 != 0) {
        return;
    }
    for (auto* entry : diag_program_textures) {
        // The picture on the GPU too (DIAG-179's read-back, logged with its words).
        if (entry->image && entry->info.num_bits == 64 && refresh_probes.size() < 64) {
            const auto& desc = entry->image->Desc();
            const u64 bytes = u64(desc.width) * desc.height * 8;
            auto buffer = device->CreateBuffer({.size = bytes,
                                                .usage = Native::Rhi::BufferUsageStorage |
                                                         Native::Rhi::BufferUsageTransferDst,
                                                .memory = Native::Rhi::MemoryKind::Readback,
                                                .name = "program texture probe"});
            if (buffer && buffer->Mapped()) {
                Begin();
                GlobalBarrier();
                Ctx().stream.cmd.copyImageToBuffer(
                    vk::Image{Handle<VkImage_T>(entry->image->NativeHandle())},
                    vk::ImageLayout::eGeneral,
                    vk::Buffer{Handle<VkBuffer_T>(buffer->NativeHandle())},
                    vk::BufferImageCopy{
                        .bufferOffset = 0,
                        .imageSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor,
                                          .mipLevel = 0,
                                          .baseArrayLayer = 0,
                                          .layerCount = 1},
                        .imageOffset = {0, 0, 0},
                        .imageExtent = {desc.width, desc.height, 1}});
                GlobalBarrier();
                refresh_probes.push_back({std::move(buffer), r.scheduler.CurrentTick() + 1, frame,
                                          fmt::format("GPU picture of {:#x} {}x{}",
                                                      entry->info.guest_address, desc.width,
                                                      desc.height)});
            }
        }
        LOG_WARNING(Render_Vulkan, "DIAG-184: frame {} {:#x} {}x{}: memory {}, uploads {}, kind {}, "
                    "needs upload {}, memory as uploaded {}, version {}, last use {}", frame,
                    entry->info.guest_address, entry->info.size.width, entry->info.size.height,
                    Native::WatchedBytes(entry->info.guest_address), entry->total_uploads.load(),
                    entry->upload_kind, entry->needs_upload.load(),
                    entry->content_hash != 0 ? (registry->MemoryUnchanged(*entry) ? "yes" : "NO")
                                             : "no hash",
                    entry->write_version.load(), entry->last_use.load());
    }
}

void NativeRenderer::CheckSmallTextures() {
    static const bool enabled = Common::DiagEnv("SHADGT_DIAG_STALE_SMALL") != nullptr;
    if (!enabled || frame % 120 != 0) {
        return;
    }
    u32 checked = 0, stale = 0;
    static u32 logged = 0;
    registry->ForEachOverlapping(0, ~VAddr{0}, [&](Native::ImageEntry& entry) {
        if (!entry.from_cpu || entry.info.guest_size > 64_KB || entry.content_hash == 0 ||
            entry.needs_upload.load(std::memory_order_relaxed) ||
            Native::UseBefore(entry, Native::StampIdle(frame, 2), Native::StampSmall)) { // FEAT-SGT-079 (stamps1)
            return;
        }
        ++checked;
        if (registry->MemoryUnchanged(entry)) {
            return;
        }
        ++stale;
        if (logged++ < 60) {
            LOG_WARNING(Render_Vulkan, "DIAG-182: frame {} texture {:#x} {}x{} {} ({:#x} bytes) "
                        "differs from its upload, not marked; memory {}", frame,
                        entry.info.guest_address, entry.info.size.width, entry.info.size.height,
                        vk::to_string(entry.info.pixel_format), entry.info.guest_size,
                        Native::WatchedBytes(entry.info.guest_address));
        }
    });
    LOG_INFO(Render_Vulkan, "DIAG-182: frame {}: {} small textures in use checked, {} differ from "
             "their upload unmarked", frame, checked, stale);
}

void NativeRenderer::ReadDrawProbes() {
    const u64 done = r.scheduler.GetWorkSemaphore()->KnownGpuTick();
    for (auto it = draw_probes.begin(); it != draw_probes.end();) {
        if (it->tick > done) {
            ++it;
            continue;
        }
        const u8* bytes = it->buffer->Mapped();
        std::string text;
        for (u32 i = 0; i < 2; ++i) {
            std::array<double, 4> sum{};
            for (u32 t = 0; t < 256; ++t) {
                if (it->bits == 32) {
                    u32 word;
                    std::memcpy(&word, bytes + (i * 256 + t) * 4, 4);
                    sum[0] += (word & 1023) / 1023.0;
                    sum[1] += ((word >> 10) & 1023) / 1023.0;
                    sum[2] += ((word >> 20) & 1023) / 1023.0;
                    sum[3] += (word >> 30) / 3.0;
                } else {
                    std::array<u16, 4> half;
                    std::memcpy(half.data(), bytes + (i * 256 + t) * 8, 8);
                    for (u32 c = 0; c < 4; ++c) {
                        const u32 e = (half[c] >> 10) & 31, m = half[c] & 1023;
                        const float v = e == 0    ? std::ldexp(float(m), -24)
                                        : e == 31 ? 0.0f
                                                  : std::ldexp(float(m | 1024), int(e) - 25);
                        sum[c] += (half[c] & 0x8000) ? -v : v;
                    }
                }
            }
            u32 first_word = 0;
            std::memcpy(&first_word, bytes + i * 256 * (it->bits / 8), 4);
            text += fmt::format(" y{}: {:.3f} {:.3f} {:.3f} a {:.3f} [{:08x}]", it->y[i],
                                sum[0] / 256, sum[1] / 256, sum[2] / 256, sum[3] / 256,
                                first_word);
            if (it->y[1] == it->y[0]) {
                break;
            }
        }
        const u64 block = 16 * 16 * (it->bits / 8);
        std::string ran;
        for (u32 i = 0; i < 2; ++i) {
            if (it->extra & (1u << i)) {
                ran += fmt::format(" {:016x}", XXH3_64bits(bytes + block * 2 + 512 * i,
                                                            it->lengths[i]));
            }
        }
        if (it->extra & 4) {
            ran += fmt::format(" tex {:016x}", XXH3_64bits(bytes + block * 2 + 1024,
                                                            it->texture_bytes));
        }
        for (u32 i = 0; i < 2; ++i) {
            if (it->vertex_lengths[i] != 0) {
                const u8* at = bytes + block * 2 + 1024 + 4096 + 512 * i;
                std::array<u32, 4> head{};
                std::memcpy(head.data(), at, std::min<u32>(it->vertex_lengths[i], 16));
                ran += fmt::format(" v {:016x} [{:08x} {:08x} {:08x} {:08x}]",
                                   XXH3_64bits(at, it->vertex_lengths[i]), head[0], head[1],
                                   head[2], head[3]);
            }
        }
        if (it->depth) {
            std::array<float, 256> z;
            std::memcpy(z.data(), bytes + block * 2 + 1024 + 4096 + 1024, sizeof(z));
            const auto [lo, hi] = std::ranges::minmax(z);
            ran += fmt::format(" depth {} ({}..{})", z[0], lo, hi);
        }
        LOG_WARNING(Render_Vulkan, "DIAG-170: frame {} draw {} sampling {:#x} {}x{} into {:#x} "
                    "{}x{}:{} | {} | recorded{} ran{}", it->frame, it->draw, it->sampled,
                    it->sampled_width, it->sampled_height, it->target, it->width, it->height,
                    text, it->bound, it->recorded, ran);
        it = draw_probes.erase(it);
    }
}

} // namespace Vulkan
