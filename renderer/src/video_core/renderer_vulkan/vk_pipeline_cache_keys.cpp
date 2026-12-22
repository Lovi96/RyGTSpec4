// REFACTOR-SGT-308: PipelineCache's graphics and compute keys, moved from vk_pipeline_cache.cpp.
#include "video_core/renderer_vulkan/vk_pipeline_cache_internal.h"

#ifdef RYTY_GPU
#include "ryty_gpu/gt7_menu_layout.h"
#include "ryty_gpu/gt7_pause_backdrop.h"
#include "shader_recompiler/gt7_map.h"
#include "core/emulator_settings.h"
#include "core/memory.h"
#include "common/game_title.h"
#include <xxhash.h>
#endif

namespace Vulkan {
#ifdef RYTY_GPU
float RytyDisplayAspect();
#endif


void PipelineCache::RefreshSwizzledBlend(u32 cb, Shader::PsColorBuffer& color_buffer,
                                         const AmdGpu::BlendControl& bc) {
    const auto& regs = Regs();
    // Dual-source blending needs attachment 0 as the only written color target. Hardware writes
    // another MRT only when it is bound, unmasked, and has a shader export format.
    const auto writes_other_mrt = [&] {
        for (u32 other = 1; other < AmdGpu::NUM_COLOR_BUFFERS; ++other) {
            if (regs.color_buffers[other] && regs.color_target_mask.GetMask(other) != 0 &&
                regs.color_export_format.GetFormat(other) != AmdGpu::ShaderExportFormat::Zero) {
                return true;
            }
        }
        return false;
    };
    const char* rejection = nullptr;
    if (cb != 0) {
        rejection = "not attachment 0";
    } else if (!instance.IsDualSourceBlendSupported()) {
        rejection = "dual-source blending unsupported";
    } else if (writes_other_mrt()) {
        rejection = "other MRT exports";
    } else if ((regs.color_shader_mask.GetMask(cb) & AmdGpu::ColorBufferMask::ComponentA) == 0) {
        rejection = "alpha not exported";
    }
    if (!rejection && LiverpoolToVK::NeedsSwizzledAlphaBlend(color_buffer.swizzle, bc)) {
        color_buffer.blend_swizzled_alpha = 1;
        return;
    }

    using NumberFormat = AmdGpu::NumberFormat;
    const auto num_format = color_buffer.num_format;
    const bool blendable_format =
        num_format == NumberFormat::Unorm || num_format == NumberFormat::Snorm ||
        num_format == NumberFormat::Srgb || num_format == NumberFormat::Float;
    if (!rejection && color_buffer.num_conversion != AmdGpu::NumberConversion::None) {
        rejection = "number conversion";
    } else if (!rejection && !blendable_format) {
        rejection = "number format";
    }
    const auto general = LiverpoolToVK::GetSwizzledFactorBlend(color_buffer.swizzle, bc);
    if (!rejection && general) {
        color_buffer.blend_swizzled_factors = 1;
        color_buffer.swizzled_color_src = general->color_src;
        color_buffer.swizzled_color_dst = general->color_dst;
        color_buffer.swizzled_alpha_src = general->alpha_src;
        color_buffer.swizzled_alpha_dst = general->alpha_dst;
        return;
    }
    if (!rejection) {
        rejection = "unsupported equation";
    }

    // Report each remaining configuration once; it still blends with the wrong lane order.
    const auto& swizzle = color_buffer.swizzle;
    const u64 config =
        u64(std::bit_cast<u32>(bc)) | u64(cb) << 32 | u64(u32(num_format)) << 36 |
        u64(swizzle.r) << 40 | u64(swizzle.g) << 44 | u64(swizzle.b) << 48 | u64(swizzle.a) << 52 |
        u64(writes_other_mrt()) << 56 |
        u64((regs.color_shader_mask.GetMask(cb) & AmdGpu::ColorBufferMask::ComponentA) != 0) << 57;
    static constexpr size_t MaxLoggedSwizzledBlends = 32;
    if (t_lookup_only || // NAT-031: job threads leave the log to the threads above
        logged_swizzled_blends.size() >= MaxLoggedSwizzledBlends ||
        !logged_swizzled_blends.insert(config).second) {
        return;
    }
    const auto blend = LiverpoolToVK::EffectiveBlend(bc);
    LOG_WARNING(Render_Vulkan,
                "Unhandled swizzled blend ({}): cb={} swizzle={},{},{},{} format={}/{} "
                "color={}*src {} {}*dst alpha={}*src {} {}*dst separate={} export_formats={:#x} "
                "shader_mask={:#x} target_mask={:#x}",
                rejection, cb, u32(swizzle.r), u32(swizzle.g), u32(swizzle.b), u32(swizzle.a),
                u32(color_buffer.data_format), u32(num_format), u32(blend.color_src),
                u32(blend.color_func), u32(blend.color_dst), u32(blend.alpha_src),
                u32(blend.alpha_func), u32(blend.alpha_dst), u32(bc.separate_alpha_blend),
                regs.color_export_format.raw, regs.color_shader_mask.raw,
                regs.color_target_mask.raw);
}

bool PipelineCache::RefreshGraphicsKey() {
    const Native::LockTime::SelScope sel_part{Native::LockTime::SelKey}; // FEAT-SGT-079 (free56)
    std::memset(&S().graphics_key, 0, sizeof(GraphicsPipelineKey));
    const auto& regs = Regs();
    auto& key = S().graphics_key;

    const bool db_enabled = regs.depth_buffer.DepthValid() || regs.depth_buffer.StencilValid();

    key.z_format = regs.depth_buffer.DepthValid() ? regs.depth_buffer.z_info.format
                                                  : AmdGpu::DepthBuffer::ZFormat::Invalid;
    key.stencil_format = regs.depth_buffer.StencilValid()
                             ? regs.depth_buffer.stencil_info.format
                             : AmdGpu::DepthBuffer::StencilFormat::Invalid;
    key.depth_clamp_enable = !regs.depth_render_override.disable_viewport_clamp;
    key.depth_clip_enable = regs.clipper_control.ZclipEnable();
    // FIX-220: DB_ALPHA_TO_MASK. GT Sport draws the track-edge overlays (grass and kerb paint over
    // the asphalt) with alpha to coverage; without it their noise-masked alpha showed as dots.
    key.alpha_to_coverage = regs.db_alpha_to_mask & 1;
    key.clip_space = regs.clipper_control.clip_space;
    key.provoking_vtx_last = regs.polygon_control.provoking_vtx_last;
    key.prim_type =
        QuadListAsTriangles() ? AmdGpu::PrimitiveType::TriangleList : regs.primitive_type;
    key.polygon_mode = regs.polygon_control.PolyMode();
    key.patch_control_points =
        regs.stage_enable.hs_en ? regs.ls_hs_config.hs_input_control_points : 0;
    key.logic_op = regs.color_control.rop3;
    key.depth_samples = db_enabled ? regs.depth_buffer.NumSamples() : 1;
    key.num_samples = key.depth_samples;
    key.cb_shader_mask = regs.color_shader_mask;

    const bool skip_cb_binding =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;

    // First pass to fill render target information needed by shader recompiler
    for (s32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS && !skip_cb_binding; ++cb) {
        const auto& col_buf = regs.color_buffers[cb];
        if (!col_buf || !regs.color_target_mask.GetMask(cb)) {
            // No attachment bound or writing to it is disabled.
            continue;
        }

        const auto data_format = col_buf.GetDataFmt();
        const auto number_format = col_buf.GetNumberFmt();
        if (Vulkan::LiverpoolToVK::TrySurfaceFormat(data_format, number_format) ==
            vk::Format::eUndefined) {
            LOG_WARNING(Render_Vulkan,
                        "Skipping draw with unsupported color target {} format: data={}, number={}",
                        cb, static_cast<u32>(data_format), static_cast<u32>(number_format));
            return false;
        }

        // Fill color target information
        auto& color_buffer = key.color_buffers[cb];
        color_buffer.data_format = data_format;
        color_buffer.num_format = number_format;
        color_buffer.num_conversion = col_buf.GetNumberConversion();
        color_buffer.export_format = regs.color_export_format.GetFormat(cb);
        color_buffer.swizzle = col_buf.Swizzle();

        const auto& bc = regs.blend_control[cb];
        color_buffer.blend_self_scale =
            bc.enable && !col_buf.info.blend_bypass &&
            (bc.color_func == AmdGpu::BlendControl::BlendFunc::Min ||
             bc.color_func == AmdGpu::BlendControl::BlendFunc::Max) &&
            bc.color_src_factor == AmdGpu::BlendControl::BlendFactor::SrcColor &&
            bc.color_dst_factor == AmdGpu::BlendControl::BlendFactor::DstColor;
        if (!col_buf.info.blend_bypass &&
            LiverpoolToVK::IsLaneDependentSwizzledBlend(color_buffer.swizzle, bc)) {
            RefreshSwizzledBlend(cb, color_buffer, bc);
        }
#ifdef RYTY_GPU
        // HDR-UI: GT Sport's UI blends SDR colours into the HDR10 display buffer.
        // Opaque draws too (the menus' solid panels and buttons), except the scene's own copy
        // into the display buffer, which samples the HDR scene (a float image; see below).
        color_buffer.hdr_ui_layer = cb == 0 && Ryty::g_hdr_output.load(std::memory_order_relaxed) &&
                                    Ryty::g_ui_layer_ready.load(std::memory_order_relaxed) &&
                                    Ryty::IsDisplayAddress(col_buf.Address());
        color_buffer.hdr_ui_alpha1 =
            color_buffer.hdr_ui_layer && !(bc.enable && !col_buf.info.blend_bypass);
#endif
    }

    // Compile and bind shader stages
    if (!RefreshGraphicsStages()) {
        return false;
    }
#ifdef RYTY_GPU
    // HDR-UI: an opaque draw into the display buffer that samples a float image is the scene's
    // copy (already HDR): it stays in the display buffer.
    if (key.color_buffers[0].hdr_ui_alpha1) {
        bool samples_float = false;
        if (const auto* fs = S().infos[u32(Shader::SwStage::Fragment)]) {
            for (const auto& image : fs->images) {
                const auto tsharp = image.GetSharp(*fs);
                samples_float |= tsharp.GetNumberFmt() == AmdGpu::NumberFormat::Float;
            }
        }
        if (samples_float) {
            key.color_buffers[0].hdr_ui_layer = 0;
            key.color_buffers[0].hdr_ui_alpha1 = 0;
            if (!RefreshGraphicsStages()) {
                return false;
            }
        }
    }
#endif

    // Second pass to mask out render targets not written by shader and fill remaining info
    u8 color_samples = 0;
    bool all_color_samples_same = true;
    for (s32 cb = 0; cb < key.num_color_attachments && !skip_cb_binding; ++cb) {
        const auto& col_buf = regs.color_buffers[cb];
        const u32 target_mask = regs.color_target_mask.GetMask(cb);
        if (!col_buf || !target_mask) {
            continue;
        }
        if ((key.mrt_mask & (1u << cb)) == 0) {
            std::memset(&key.color_buffers[cb], 0, sizeof(Shader::PsColorBuffer));
            continue;
        }

        // Fill color blending information
        if (regs.blend_control[cb].enable && !col_buf.info.blend_bypass) {
            key.blend_controls[cb] = regs.blend_control[cb];
        }

        // Apply swizzle to target mask
        key.write_masks[cb] =
            vk::ColorComponentFlags{key.color_buffers[cb].swizzle.ApplyMask(target_mask)};
        if (key.color_buffers[cb].hdr_ui_layer) {
            key.write_masks[cb] |= vk::ColorComponentFlagBits::eA; // HDR-UI: coverage
        }

        // Fill color samples
        const u8 prev_color_samples = std::exchange(color_samples, col_buf.NumSamples());
        all_color_samples_same &= color_samples == prev_color_samples || prev_color_samples == 0;
        key.color_samples[cb] = color_samples;
        key.num_samples = std::max(key.num_samples, color_samples);
    }

#ifdef RYTY_GPU
    if (RytyGhost::ShouldSmooth(regs)) {
        key.blend_controls[0] = RytyGhost::SmoothBlendControl();
    }
    const auto* fs = S().infos[u32(Shader::SwStage::Fragment)];
    const auto* vs = S().infos[u32(Shader::SwStage::Vertex)];
    if (fs && vs && fs->pgm_hash == Gt7PauseBackdrop::FragmentHash &&
        vs->pgm_hash == Gt7PauseBackdrop::VertexHash && key.mrt_mask == 1 &&
        key.num_color_attachments == 1 && key.num_samples == 1 && !db_enabled &&
        key.logic_op == AmdGpu::ColorControl::LogicOp::Copy &&
        !key.blend_controls[0].enable &&
        regs.color_buffers[0].Height() == Gt7PauseBackdrop::CaptureHeight && Common::IsGt7() &&
        Gt7MenuLayout::Is16By10(RytyDisplayAspect())) {
        const auto& color = key.color_buffers[0];
        const auto format = LiverpoolToVK::TrySurfaceFormat(color.data_format, color.num_format);
        if (!color.hdr_ui_layer &&
            instance.IsFormatSupported(format, vk::FormatFeatureFlagBits2::eColorAttachmentBlend)) {
            key.blend_controls[0] = Gt7PauseBackdrop::AttenuateColor();
        }
    }
#endif

    // Force all color samples to match depth samples to avoid unsupported MSAA configuration
    if (color_samples != 0) {
        const bool depth_mismatch = db_enabled && color_samples != key.depth_samples;
        if (!all_color_samples_same && !instance.IsMixedAnySamplesSupported() ||
            all_color_samples_same && depth_mismatch && !instance.IsMixedDepthSamplesSupported()) {
            key.color_samples.fill(key.depth_samples);
            key.num_samples = key.depth_samples;
        }
    }

    return true;
}

bool PipelineCache::RefreshGraphicsStages() {
    const auto& regs = Regs();
    auto& key = S().graphics_key;
    S().fetch_shader = nullptr;
    S().stage_deferred = false; // FIX-078
    S().key_uses_legacy = false; // D10
    S().legacy_failed = false;

    // FIX-027: a shader program register pointing outside guest memory (GT Sport's dealership had
    // a pixel shader at 0x100) crashed the emulator reading the program. Skip such a draw, like
    // the GPU would fault on it rather than take the system down. Checked again only when an
    // address changes. -DisablePerf 36 reads it anyway.
    static const bool check_programs = Common::PerfFeatureEnabled(36);
    if (check_programs) {
        // FIX-GTS-361: an address checked once stayed trusted after the game unmapped it, and the
        // read-ahead later read a program there (car selection unloads cars; GPU recorder crash
        // reading 0x1020429c00 in SearchBinaryInfo). Forget the checked addresses after any
        // unmap. Per thread: several threads refresh keys, and the shared array had no lock.
        thread_local std::array<VAddr, 6> checked{};
        thread_local u64 checked_unmaps = 0;
        if (const u64 unmaps = g_guest_unmaps.load(std::memory_order_acquire); unmaps != checked_unmaps) {
            checked.fill(0);
            checked_unmaps = unmaps;
        }
        for (u32 stage = 0; stage < checked.size(); ++stage) {
            const auto* pgm = regs.ProgramForStage(stage);
            const VAddr address = pgm ? pgm->Address<VAddr>() : 0;
            if (retry_ahead_inputs && regs.stage_enable.IsStageEnabled(stage) && address) {
                const auto& owned = retry_ahead_inputs->stages[stage];
                if (!owned || owned->program.guest_base != address) return false;
                continue;
            }
            if (!regs.stage_enable.IsStageEnabled(stage) || address == 0 ||
                address == checked[stage]) {
                continue;
            }
            auto* memory = Core::Memory::Instance();
            if (!memory->IsValidMapping(address, 8) || !memory->IsMappedAddress(address)) {
                static std::atomic<u32> skipped{};
                if (const u32 n = ++skipped; n <= 20 || n % 500 == 0) {
                    LOG_WARNING(Render_Vulkan,
                                "FIX-027: draw {} skipped: hardware stage {} program at {:#x} is "
                                "not in guest memory ({})",
                                n, stage, address, regs_override ? "read-ahead" : "draw");
                }
                return false;
            }
            if (!t_lookup_only) { // NAT-031: job threads only read the list
                checked[stage] = address;
            }
        }
    }

    Shader::Backend::Bindings binding{};
    bool stage_failed = false;
    const auto bind_stage = [&](HwStage stage_in, SwStage stage_out) -> bool {
        const auto stage_in_idx = static_cast<u32>(stage_in);
        const auto stage_out_idx = static_cast<u32>(stage_out);
        if (!regs.stage_enable.IsStageEnabled(stage_in_idx)) {
            key.stage_hashes[stage_out_idx] = 0;
            S().infos[stage_out_idx] = nullptr;
            return false;
        }

        const auto* pgm = regs.ProgramForStage(stage_in_idx);
        if (!pgm || !pgm->Address<u32*>()) {
            key.stage_hashes[stage_out_idx] = 0;
            S().infos[stage_out_idx] = nullptr;
            return false;
        }

        const auto* owned = retry_ahead_inputs ? &retry_ahead_inputs->stages[stage_in_idx] : nullptr;
        if (owned && (!*owned || (*owned)->program.guest_base != pgm->Address<VAddr>())) {
            stage_failed = true;
            return true;
        }
        if (owned && !DirectOnlyRetryProgram((**owned).program.hash)) {
            stage_failed = true;
            return true;
        }
        auto params = [&]() -> Shader::ShaderParams {
            if (owned) {
                const auto& saved = **owned;
                return MakeOwnedShaderParams(pgm->user_data, saved.program);
            }
            return AmdGpu::GetParams(*pgm);
        }();
#ifdef RYTY_GPU
        // FIX-GT7-302: fingerprint the same bytes the compiler receives. The
        // guest can unmap or recycle the program's pages before translation.
        std::array<u32, Shader::Gt7Map::CodeWords> map_code;
        if (params.hash == Shader::Gt7Map::GuestHash && stage_out == SwStage::Fragment &&
            params.code.size() == map_code.size() && Common::IsGt7() &&
            EmulatorSettings.IsHdrAllowed() && !EmulatorSettings.IsPatchShaders() &&
            Gt7MenuLayout::Is16By10(RytyDisplayAspect())) {
            if (!Core::RytyMemory::GuardedCopy(map_code.data(), params.code.data(),
                                               params.code.size_bytes())) {
                stage_failed = true;
                return true;
            }
            params.source_base = params.Base();
            params.code = map_code;
            if (XXH3_64bits(map_code.data(), params.code.size_bytes()) == Shader::Gt7Map::CodeHash) {
                params.hash = Shader::Gt7Map::Variant;
            }
        }
#endif
        Shader::ReplayInputs replay{};
        const auto* previous_replay = Shader::t_replay;
        if (owned) {
            replay.flat = &(**owned).flat;
            Shader::t_replay = &replay;
        }
        SCOPE_EXIT { Shader::t_replay = previous_replay; };
        std::tie(S().infos[stage_out_idx], S().modules[stage_out_idx], key.stage_hashes[stage_out_idx]) =
            GetProgram(stage_in, stage_out, params, binding);
        if (!S().modules[stage_out_idx]) {
            stage_failed = true; // FIX-034: the shader could not be translated
        }
        return true;
    };

    S().infos.fill(nullptr);
    S().modules.fill(nullptr);

    bind_stage(HwStage::Fragment, SwStage::Fragment);

    const auto* fs_info = S().infos[static_cast<u32>(SwStage::Fragment)];
    key.mrt_mask = fs_info ? fs_info->mrt_mask : 0u;
    key.num_color_attachments = std::bit_width(key.mrt_mask);
    if (key.num_color_attachments > AmdGpu::NUM_COLOR_BUFFERS) {
        LOG_WARNING(Render_Vulkan, "Skipping draw with invalid MRT mask {:#x}", key.mrt_mask);
        return false;
    }

    switch (regs.stage_enable.raw) {
    case AmdGpu::ShaderStageEnable::VgtStages::EsGs:
        if (!instance.IsGeometryStageSupported()) {
            LOG_WARNING(Render_Vulkan, "Geometry shader stage unsupported, skipping");
            return false;
        }
        if (regs.vgt_gs_mode.onchip || regs.vgt_strmout_config.raw) {
            LOG_WARNING(Render_Vulkan, "Geometry shader features unsupported, skipping");
            return false;
        }
        if (!bind_stage(HwStage::Export, SwStage::Vertex)) {
            return false;
        }
        if (!bind_stage(HwStage::Geometry, SwStage::Geometry)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::LsHs:
        if (!instance.IsTessellationSupported()) {
            return false;
        }
        if (!bind_stage(HwStage::Hull, SwStage::TessellationControl)) {
            return false;
        }
        if (const auto* hull = S().infos[u32(SwStage::TessellationControl)];
            !hull || !SaneTessConstants(*hull, liverpool, regs_override != nullptr)) {
            return false; // FIX-058: the local stage reads the hull's constants
        }
        if (!bind_stage(HwStage::Vertex, SwStage::TessellationEval)) {
            return false;
        }
        if (!bind_stage(HwStage::Local, SwStage::Vertex)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::LsHsEsGs:
        if (!instance.IsTessellationSupported()) {
            return false;
        }
        if (!instance.IsGeometryStageSupported()) {
            LOG_WARNING(Render_Vulkan, "Geometry shader stage unsupported, skipping");
            return false;
        }
        if (regs.vgt_gs_mode.onchip || regs.vgt_strmout_config.raw) {
            LOG_WARNING(Render_Vulkan, "Geometry shader features unsupported, skipping");
            return false;
        }
        if (!bind_stage(HwStage::Hull, SwStage::TessellationControl)) {
            return false;
        }
        if (const auto* hull = S().infos[u32(SwStage::TessellationControl)];
            !hull || !SaneTessConstants(*hull, liverpool, regs_override != nullptr)) {
            return false; // FIX-058: the local stage reads the hull's constants
        }
        if (!bind_stage(HwStage::Export, SwStage::TessellationEval)) {
            return false;
        }
        if (!bind_stage(HwStage::Local, SwStage::Vertex)) {
            return false;
        }
        if (!bind_stage(HwStage::Geometry, SwStage::Geometry)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::Vs:
        bind_stage(HwStage::Vertex, SwStage::Vertex);
        break;
    default:
        LOG_WARNING(Render_Vulkan, "unimplemented shader stage {}", (u32)regs.stage_enable.raw);
        return false;
    }
    if (stage_failed) {
        return false;
    }

    const auto* vs_info = S().infos[static_cast<u32>(SwStage::Vertex)];
    if (vs_info && S().fetch_shader && !instance.IsVertexInputDynamicState()) {
        // Without vertex input dynamic state, the pipeline needs to specialize on format.
        // Stride will still be handled outside the pipeline using dynamic state.
        const Native::LockTime::SelScope sel_part{Native::LockTime::SelVertexFmt}; // FEAT-SGT-079 (free56)
        u32 vertex_binding = 0;
        for (const auto& attrib : S().fetch_shader->attributes) {
            const auto& buffer = attrib.GetSharp(*vs_info);
            ASSERT_MSG(vertex_binding < MaxVertexBufferCount,
                       "Vertex attribute binding count exceeded limit: {} >= {}", vertex_binding,
                       MaxVertexBufferCount);
            const auto data_format = buffer.GetDataFmt();
            const auto number_format = buffer.GetNumberFmt();
            const auto format = Vulkan::LiverpoolToVK::TrySurfaceFormat(data_format, number_format);
            if (format == vk::Format::eUndefined) {
                LOG_WARNING(Render_Vulkan,
                            "Skipping draw with unsupported vertex attribute {} format: data={}, "
                            "number={}",
                            vertex_binding, static_cast<u32>(data_format),
                            static_cast<u32>(number_format));
                return false;
            }
            key.vertex_buffer_formats[vertex_binding++] = format;
        }
    }

    return true;
}

bool PipelineCache::RefreshComputeKey() {
    const Native::LockTime::SelScope sel_part{Native::LockTime::SelKey}; // FEAT-SGT-079 (free56)
    S().key_uses_legacy = false; // D10
    S().legacy_failed = false;
    Shader::Backend::Bindings binding{};
    const auto& cs_pgm = liverpool->DrawCsRegs();
    const auto cs_params = AmdGpu::GetParams(cs_pgm);
    std::tie(S().infos[0], S().modules[0], compute_key.value) =
        GetProgram(HwStage::Compute, SwStage::Compute, cs_params, binding);
    return S().modules[0] != nullptr; // FIX-034: false when the shader could not be translated
}

} // namespace Vulkan
namespace Shader::Optimization {
extern thread_local std::span<const u32> g_diag_compiling_code;
extern thread_local u64 g_diag_compiling_hash;
} // namespace Shader::Optimization
namespace Vulkan {

} // namespace Vulkan
