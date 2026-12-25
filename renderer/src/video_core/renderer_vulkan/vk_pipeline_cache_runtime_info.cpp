// REFACTOR-SGT-308: PipelineCache's runtime info and output maps, moved from vk_pipeline_cache.cpp.
#include "common/read_once.h"
#include "video_core/renderer_vulkan/smooth_mirror.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache_internal.h"

namespace Vulkan {


u32 TessLdsEmulation(const AmdGpu::Regs& regs) {
    // FIX-227 mode 2: a writer pass, a full barrier and scratch reads for every tessellated draw
    // with several patches a group, for hull shaders that read other patches' control points.
    // PERF-SGT-155: off by default on AMD's driver. On a Radeon 610M it cost 7.7% of GT7's GPU
    // time (Tokyo rain replay paused on the chase cam: 176.2 -> 162.7 ms a frame), and GT7's
    // race-start close-ups, the black car patches it was made for (on NVIDIA), showed none
    // without it.
    // PERF-SGT-459: off by default on every GPU. On an RTX 4070 Laptop GT7's tessellated draws
    // were 13.9 ms of a frame's 19.7 ms of GPU draw time with it (Tokyo cockpit replay paused in
    // the tunnel, 711 of 3,643 draws), and the frame went from 38-39 to 43 a second without it;
    // the replay's opening close-ups showed no black patches. The depth pyramid those hull
    // shaders cull against has been corrected since FIX-227 (FIX-226, FIX-228, FIX-GT7-028).
    // SHADGT_TESS_LDS_EMULATION=2 turns it on, on any GPU.
    static const u32 mode = [] {
        const char* env = std::getenv("SHADGT_TESS_LDS_EMULATION");
        return env && *env ? u32(env[0] - '0') : 0u;
    }();
    if (mode == 0 || !regs.stage_enable.hs_en || regs.ls_hs_config.hs_input_control_points == 0 ||
        regs.ls_hs_config.num_patches <= 1) return 0;
    const auto [top, bottom] = regs.AaSampleMask();
    return TessLdsModeForMask(mode, top, bottom);
}
using Shader::Output;

static u32 MapOutputs(std::span<Shader::OutputMap, 3> outputs, const AmdGpu::VsOutputControl& ctl) {
    u32 num_outputs = 0;

    if (ctl.vs_out_misc_enable) {
        auto& misc_vec = outputs[num_outputs++];
        misc_vec[0] = ctl.use_vtx_point_size ? Output::PointSize : Output::None;
        misc_vec[1] = ctl.use_vtx_edge_flag
                          ? Output::EdgeFlag
                          : (ctl.use_vtx_gs_cut_flag ? Output::GsCutFlag : Output::None);
        misc_vec[2] =
            ctl.use_vtx_kill_flag
                ? Output::KillFlag
                : (ctl.use_vtx_render_target_idx ? Output::RenderTargetIndex : Output::None);
        misc_vec[3] = ctl.use_vtx_viewport_idx ? Output::ViewportIndex : Output::None;
    }

    if (ctl.vs_out_ccdist0_enable) {
        auto& ccdist0 = outputs[num_outputs++];
        ccdist0[0] = ctl.IsClipDistEnabled(0)
                         ? Output::ClipDist0
                         : (ctl.IsCullDistEnabled(0) ? Output::CullDist0 : Output::None);
        ccdist0[1] = ctl.IsClipDistEnabled(1)
                         ? Output::ClipDist1
                         : (ctl.IsCullDistEnabled(1) ? Output::CullDist1 : Output::None);
        ccdist0[2] = ctl.IsClipDistEnabled(2)
                         ? Output::ClipDist2
                         : (ctl.IsCullDistEnabled(2) ? Output::CullDist2 : Output::None);
        ccdist0[3] = ctl.IsClipDistEnabled(3)
                         ? Output::ClipDist3
                         : (ctl.IsCullDistEnabled(3) ? Output::CullDist3 : Output::None);
    }

    if (ctl.vs_out_ccdist1_enable) {
        auto& ccdist1 = outputs[num_outputs++];
        ccdist1[0] = ctl.IsClipDistEnabled(4)
                         ? Output::ClipDist4
                         : (ctl.IsCullDistEnabled(4) ? Output::CullDist4 : Output::None);
        ccdist1[1] = ctl.IsClipDistEnabled(5)
                         ? Output::ClipDist5
                         : (ctl.IsCullDistEnabled(5) ? Output::CullDist5 : Output::None);
        ccdist1[2] = ctl.IsClipDistEnabled(6)
                         ? Output::ClipDist6
                         : (ctl.IsCullDistEnabled(6) ? Output::CullDist6 : Output::None);
        ccdist1[3] = ctl.IsClipDistEnabled(7)
                         ? Output::ClipDist7
                         : (ctl.IsCullDistEnabled(7) ? Output::CullDist7 : Output::None);
    }

    return num_outputs;
}

/// SHD-004: a color target as far as a pixel shader's translation reads it: the export format,
/// the number class of the output, the conversion, which source channel each channel takes (a
/// constant channel, as formats without alpha have, takes its own, as the translation does) and
/// the blend emulation. A target the draw doesn't bind is translated as a float target with the
/// usual packed export (its writes go nowhere: the pass has no attachment there), so a pixel
/// shader translates the same into passes with one target or two and into float targets of other
/// formats (two in five of GT Sport's pixel shader translations differed only in that).
static Shader::PsColorBuffer TranslationColorBuffer(const Shader::PsColorBuffer& cb,
                                                    bool unorm_fixup) {
    if (unorm_fixup || cb.blend_self_scale || cb.blend_swizzled_alpha ||
        cb.blend_swizzled_factors) {
        return cb; // these read the target's format too
    }
    Shader::PsColorBuffer out{};
    out.data_format = AmdGpu::DataFormat::Format16_16_16_16;
    if (cb.data_format == AmdGpu::DataFormat::FormatInvalid) {
        out.num_format = AmdGpu::NumberFormat::Float;
        out.export_format = AmdGpu::ShaderExportFormat::ABGR_FP16;
        out.swizzle = AmdGpu::IdentityMapping;
        return out;
    }
    switch (AmdGpu::GetNumberClass(cb.num_format)) {
    case AmdGpu::NumberClass::Uint:
        out.num_format = AmdGpu::NumberFormat::Uint;
        break;
    case AmdGpu::NumberClass::Sint:
        out.num_format = AmdGpu::NumberFormat::Sint;
        break;
    default:
        out.num_format = AmdGpu::NumberFormat::Float;
        break;
    }
    out.num_conversion = cb.num_conversion;
    out.export_format = cb.export_format;
    for (u32 i = 0; i < 4; ++i) {
        out.swizzle.array[i] =
            AmdGpu::CompSwizzle(u32(AmdGpu::CompSwizzle::Red) + cb.swizzle.Map(i));
    }
    return out;
}

// FIX-SGT-319: notes a pixel shader's exports to the depth target: EXP (0b111110 in bits 31:26)
// with target MRTZ (8, bits 9:4), its enabled components (en, bits 3:0) and compression (bit 10).
// Every code word is read as if it began an instruction, so a constant that looks like one only
// adds an export to compare.
static void NoteDepthExport(const AmdGpu::ShaderProgram& program) {
    const auto params = AmdGpu::GetParams(program);
    if (Shader::DepthExportNotes::Known(params.hash)) {
        return;
    }
    u32 exports = 0;
    for (const u32 word : params.code) {
        if ((word >> 26) == 0b111110 && ((word >> 4) & 0x3f) == 8) {
            exports |= 1u << (word & 0xf);
            if ((word >> 10) & 1) {
                exports |= Shader::DepthExportNotes::Compressed;
            }
        }
    }
    Shader::DepthExportNotes::Note(params.hash, exports);
}

bool PipelineCache::ReadsVertexValues(const AmdGpu::ShaderProgram& program) {
    // shadgt7 FIX-217: whether a pixel shader has a V_INTERP_MOV_F32 selecting P10 or P20 (a
    // vertex's own attribute value; P0 is the provoking vertex, which flat inputs give anyway).
    // VINTRP is 0b110010 in bits 31:26, the opcode in 17:16 (2: MOV) and the selector in 7:0.
    // Each program's answer is kept by its code address (job threads look keys up too).
    const VAddr address = program.Address<VAddr>();
    {
        std::scoped_lock lk{vertex_value_mutex};
        if (const auto it = vertex_value_programs.find(address); it != vertex_value_programs.end()) {
            return it->second;
        }
    }
    const auto params = AmdGpu::GetParams(program);
    bool found = false;
    for (const u32 word : params.code) {
        if ((word >> 26) == 0b110010 && ((word >> 16) & 3) == 2 && (word & 0xff) < 2) {
            found = true;
            break;
        }
    }
    std::scoped_lock lk{vertex_value_mutex};
    if (vertex_value_programs.emplace(address, found).second) {
        // DIAG-222 (port, diagnosis, SHADGT_DIAG_BARY_COUNT): how many pixel shaders read
        // per-vertex values; counted under the mutex, on any GPU (see BuildRuntimeInfo).
        static u32 programs = 0, matching = 0;
        ++programs;
        matching += found;
        static const bool diag = Common::DiagEnv("SHADGT_DIAG_BARY_COUNT") != nullptr;
        if (diag && (found || programs % 100 == 0)) {
            LOG_WARNING(Render_Vulkan,
                        "DIAG-222: {} of {} pixel shaders read vertex values ({:#x}{})",
                        matching, programs, params.hash, found ? " does" : "");
        }
    }
    return found;
}

// PERF-SGT-126: AMD-307's two position copies go right after the vertex stage's exports instead
// of at locations 30/31. At 30/31, AMD's older shader compiler compiled each new pixel shader a
// second time when its pipeline was linked from libraries (GT7, Radeon iGPU, cold: link 553 ms
// a pipeline, 0 ms with the copies here; 1172 -> 447 ms of compiling a pipeline). Only for a
// plain vertex shader feeding the pixel shader (no geometry or tessellation stage), where the
// pixel shader's input locations are the export indices (no clip distance emulation on AMD).
// Both shaders take the location from the same register. SHADGT_ORDER_COMPACT=0 keeps 30/31.
static u8 CompactOrderLocation(const AmdGpu::Regs& regs) {
    static const bool compact = [] {
        const char* env = std::getenv("SHADGT_ORDER_COMPACT");
        return !(env && env[0] == '0');
    }();
    if (!compact || regs.stage_enable.IsStageEnabled(static_cast<u32>(HwStage::Geometry)) ||
        regs.stage_enable.IsStageEnabled(static_cast<u32>(HwStage::Local))) {
        return 0;
    }
    return static_cast<u8>(regs.vs_output_config.NumExports());
}

const Shader::RuntimeInfo& PipelineCache::BuildRuntimeInfo(HwStage stage, SwStage l_stage) {
    auto& info = S().runtime_infos[u32(l_stage)];
    const auto& regs = Regs();
    const auto BuildCommon = [&](const auto& program) {
        info.props.num_user_data = program.settings.num_user_regs;
        info.props.num_input_vgprs = program.settings.vgpr_comp_cnt;
        info.props.num_allocated_vgprs = program.NumVgprs();
        info.props.fp_denorm_mode32 = program.settings.fp_denorm_mode32;
        info.props.fp_denorm_mode16_64 = program.settings.fp_denorm_mode64;
        info.props.fp_round_mode32 = program.settings.fp_round_mode32;
        info.props.fp_round_mode16_64 = program.settings.fp_round_mode64;
    };
    info.Initialize(stage, l_stage);
    switch (stage) {
    case HwStage::Local: {
        BuildCommon(regs.ls_program);
        Shader::TessellationDataConstantBuffer tess_constants{};
        const auto* hull_info = S().infos[u32(SwStage::TessellationControl)];
        if (hull_info) { // FIX-058: no hull info when its draw is skipped
            hull_info->ReadTessConstantBuffer(tess_constants);
        }
        info.hw.ls.ls_stride = tess_constants.ls_stride;
        break;
    }
    case HwStage::Hull:
        BuildCommon(regs.hs_program);
        break;
    case HwStage::Export:
        BuildCommon(regs.es_program);
        info.hw.es.vertex_data_size = regs.vgt_esgs_ring_itemsize;
        break;
    case HwStage::Geometry: {
        BuildCommon(regs.gs_program);
        info.hw.gs.num_outputs = MapOutputs(info.hw.gs.outputs, regs.vs_output_control);
        info.hw.gs.output_vertices = regs.vgt_gs_max_vert_out;
        info.hw.gs.num_invocations =
            regs.vgt_gs_instance_cnt.IsEnabled() ? regs.vgt_gs_instance_cnt.count : 1;
        if (regs.stage_enable.raw == AmdGpu::ShaderStageEnable::LsHsEsGs) {
            info.hw.gs.in_primitive = [&]() {
                switch (regs.tess_config.topology) {
                case AmdGpu::TessellationTopology::Point:
                    return AmdGpu::PrimitiveType::PointList;
                case AmdGpu::TessellationTopology::Line:
                    return AmdGpu::PrimitiveType::LineList;
                case AmdGpu::TessellationTopology::TriangleCw:
                case AmdGpu::TessellationTopology::TriangleCcw:
                    return AmdGpu::PrimitiveType::TriangleList;
                default:
                    UNREACHABLE();
                }
            }();
        } else {
            info.hw.gs.in_primitive = regs.primitive_type;
        }
        for (u32 stream_id = 0; stream_id < Shader::GsMaxOutputStreams; ++stream_id) {
            info.hw.gs.out_primitive[stream_id] =
                regs.vgt_gs_out_prim_type.GetPrimitiveType(stream_id);
        }
        info.hw.gs.in_vertex_data_size = regs.vgt_esgs_ring_itemsize;
        info.hw.gs.out_vertex_data_size = regs.vgt_gs_vert_itemsize[0];
        info.hw.gs.mode = regs.vgt_gs_mode.mode;
        const auto params_vc = AmdGpu::GetParams(regs.vs_program);
        info.hw.gs.vs_copy = params_vc.code;
        info.hw.gs.vs_copy_hash = params_vc.hash;
        DumpShader(info.hw.gs.vs_copy, info.hw.gs.vs_copy_hash, Shader::HwStage::Vertex, 0,
                   "copy.bin");
        break;
    }
    case HwStage::Vertex: {
        BuildCommon(regs.vs_program);
        info.hw.vs.user_clip_plane_mask = regs.clipper_control.user_clip_plane_enable;
        info.hw.vs.num_outputs = MapOutputs(info.hw.vs.outputs, regs.vs_output_control);
        info.hw.vs.emulate_depth_negative_one_to_one =
            !instance.UsesDepthClipControl() && // FIX-GTS-443
            regs.clipper_control.clip_space == AmdGpu::ClipSpace::MinusWToW;
        info.hw.vs.clip_disable = regs.IsClipDisabled();
        info.hw.vs.depth_min_offset = DepthMinOffset( // FIX-SGT-124
            regs, instance.GetDriverID() == vk::DriverId::eAmdProprietary);
        info.hw.vs.order_location = profile.vertex_order_check && !IsTessEmulatedDraw() &&
                                            regs.vs_output_config.NumExports() + 2 <= 30
                                        ? CompactOrderLocation(regs)
                                        : u8{0};
        break;
    }
    case HwStage::Fragment: {
        BuildCommon(regs.ps_program);
        info.hw.fs.en_flags = regs.ps_input_ena;
        info.hw.fs.addr_flags = regs.ps_input_addr;
        info.hw.fs.num_inputs = regs.num_interp;
        // FIX-419-GTS (follows FIX-GT7-061): the launcher's opt-in, off when unset.
        static constinit Common::ReadOnce<bool> direct_barycentric_requested_once;
        const bool direct_barycentric_requested = direct_barycentric_requested_once([&] { return SingleSampleBarycentricRequested(); });
        // shadgt7 FIX-217: only for the fragment shaders 217d4011 is about (a V_INTERP_MOV reading
        // a vertex's own value, P10 or P20); every other shader keeps the hardware interpolation
        // and its translation and cache entries. On for all fragment shaders, it made AMD
        // retranslate and recompile everything with heavier shaders.
        // SHADGT_AMD_BARYCENTRIC_ALL=1: all, as before.
        static const bool all_shaders = [] {
            const char* env = std::getenv("SHADGT_AMD_BARYCENTRIC_ALL");
            return env && env[0] == '1';
        }();
        const bool candidate = UseSingleSampleBarycentric(
            instance.GetVendorID(), profile.supports_fragment_shader_barycentric,
            S().graphics_key.num_samples, direct_barycentric_requested);
        info.hw.fs.single_sample_barycentric =
            candidate && (all_shaders || ReadsVertexValues(regs.ps_program));
        static const bool diag_count = Common::DiagEnv("SHADGT_DIAG_BARY_COUNT") != nullptr;
        if (diag_count) {
            ReadsVertexValues(regs.ps_program); // DIAG-222 (port): counted on any GPU
        }
        info.hw.fs.front_face_all_bits = regs.barycentric_control.front_face_all_bits;
        info.hw.fs.quad_sample_mask = regs.AaSampleMask() != std::array{~0u, ~0u};
        info.hw.fs.num_samples =
            regs.ps_input_addr.sample_coverage_ena && regs.ps_input_ena.sample_coverage_ena
                ? regs.aa_config.NumSamples()
                : 1;
        info.hw.fs.z_export_format = regs.z_export_format;
        u8 stencil_ref_export_enable = regs.depth_shader_control.stencil_op_val_export_enable |
                                       regs.depth_shader_control.stencil_test_val_export_enable;
        info.hw.fs.mrtz_mask = regs.depth_shader_control.z_export_enable |
                               (stencil_ref_export_enable << 1) |
                               (regs.depth_shader_control.mask_export_enable << 2) |
                               (regs.depth_shader_control.coverage_to_mask_enable << 3);
        NoteDepthExport(regs.ps_program); // FIX-SGT-319
        // NEO-GT7-005: in the PS4 Pro mode, a draw rasterizing more samples (its depth's) than
        // one of its colour targets has fragments runs its pixel shader once per pixel, where
        // Vulkan requires it: VK_NV_framebuffer_mixed_samples (per-sample shading with fewer
        // colour samples lost the GPU, writing to address 0). VK_AMD_mixed_attachment_samples
        // has no such rule: AMD keeps the shader as it is. SHADGT_NEO_PIXEL_RATE=0: as before.
        static const bool neo_pixel_rate = [] {
            const char* env = std::getenv("SHADGT_NEO_PIXEL_RATE");
            return Libraries::Kernel::sceKernelIsNeoMode() != 0 && // NEO-GTS-505: both games
                   !(env && env[0] == '0');
        }();
        if (neo_pixel_rate && instance.IsMixedDepthSamplesSupported() &&
            !instance.IsMixedAnySamplesSupported()) {
            const u32 raster = S().graphics_key.num_samples; // the depth's, at this point
            bool fewer = false;
            for (u32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
                const auto& col_buf = regs.color_buffers[cb];
                if (col_buf && regs.color_target_mask.GetMask(cb) != 0) {
                    fewer |= col_buf.NumSamples() < raster;
                }
            }
            if (fewer) {
                info.hw.fs.mrtz_mask |= Shader::HwFragmentRuntimeInfo::MrtzPixelRate;
                static std::atomic<u32> logged{};
                if (logged.fetch_add(1, std::memory_order_relaxed) < 3) {
                    LOG_WARNING(Render_Vulkan,
                                "NEO-GT7-005: pixel shader at {:#x} runs once per pixel: {} "
                                "raster samples, fewer colour fragments (mixed samples)",
                                regs.ps_program.Address<VAddr>(), raster);
                }
            }
        }
        // NEO-GTS-511: a 2-sample draw that takes the game's sample positions (a GPU with a 2x2
        // grid for 2 samples) and runs its pixel shader per sample reads its per-sample
        // barycentrics at those positions: InterpolateAtOffset with the positions table the draw
        // pushes in PushData::quad_sample_mask (MrtzSampleTable). Without it the translation uses
        // InterpolateAtSample, which pipelines with custom positions must not use, and such a
        // pipeline kept the standard positions on the depth every other draw wrote at the game's
        // (black blocks in GT7's trees: their alpha-tested depth passes run per sample). The
        // table needs that push slot free: no game AA mask (it would use it), no hull shader
        // (FIX-227's LDS emulation puts its scratch address there). Else the shader runs once
        // per pixel (centre, sample 0) at the game's positions: it loses its per-sample alpha
        // test, never the depth's positions. Only where the translation would interpolate at a
        // sample (KHR barycentrics; AMD's explicit vertex parameter interpolates at the
        // positions itself).
        if (!info.hw.fs.PixelRate() && info.hw.fs.addr_flags.persp_sample_ena &&
            !profile.supports_amd_shader_explicit_vertex_parameter &&
            profile.supports_fragment_shader_barycentric &&
            !info.hw.fs.single_sample_barycentric) {
            u32 raster = S().graphics_key.num_samples; // the depth's, at this point
            for (u32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
                const auto& col_buf = regs.color_buffers[cb];
                if (col_buf && regs.color_target_mask.GetMask(cb) != 0) {
                    raster = std::max<u32>(raster, col_buf.NumSamples());
                }
            }
            if (raster == 2 && instance.TakesSampleLocations(2)) {
                // NEO-GTS-513: the slot is taken only where FIX-227 emulates the LDS
                // (TessLdsEmulation), not by every hull shader.
                const bool table = instance.TakesSampleTable() && !info.hw.fs.quad_sample_mask &&
                                   TessLdsEmulation(regs) == 0;
                info.hw.fs.mrtz_mask |=
                    table ? Shader::HwFragmentRuntimeInfo::MrtzSampleTable
                          : u8(Shader::HwFragmentRuntimeInfo::MrtzPixelRate |
                               Shader::HwFragmentRuntimeInfo::MrtzPixelRateFallback);
                static std::atomic<u32> logged_table{};
                static std::atomic<u32> logged_pixel{};
                if ((table ? logged_table : logged_pixel).fetch_add(1, std::memory_order_relaxed) <
                    3) {
                    LOG_WARNING(Render_Vulkan,
                                "NEO-GTS-511: pixel shader at {:#x} (2 samples, per-sample "
                                "inputs): {}",
                                regs.ps_program.Address<VAddr>(),
                                table ? "per sample at the game's positions (table)"
                                : !instance.TakesSampleTable()
                                    ? "once per pixel (interpolation offsets out of range)"
                                : info.hw.fs.quad_sample_mask ? "once per pixel (AA mask set)"
                                                              : "once per pixel (hull shader LDS)");
                }
            }
        }
        // NEO-GTS-512: a pixel-rate shader (NEO-GT7-005: the checkerboard's colour draws under
        // NVIDIA's mixed samples) of a 2-sample draw at the game's positions reads its
        // per-sample barycentrics at the game's sample 0, with the positions table: where the
        // PS4 Pro shades the colour (its UVs, velocities and derivatives), not at the centre of
        // the checkerboard pixel (painted lines zigzagged half a 4K pixel). FragCoord too when
        // SPI_BARYC_CNTL puts it at the sample. Same slot rule as the per-sample table: with a
        // game AA mask or a hull shader (FIX-227) it stays at the centre, as before.
        // SHADGT_NEO_SAMPLE0=0: at the centre.
        static const bool neo_sample0 = [] {
            const char* env = std::getenv("SHADGT_NEO_SAMPLE0");
            return !(env && env[0] == '0');
        }();
        const bool fragcoord_at_sample = regs.barycentric_control.pos_float_location == 2 &&
                                         (regs.ps_input_addr.pos_x_float_ena ||
                                          regs.ps_input_addr.pos_y_float_ena);
        if (neo_sample0 && info.hw.fs.PixelRate() &&
            !(info.hw.fs.mrtz_mask & Shader::HwFragmentRuntimeInfo::MrtzPixelRateFallback) &&
            (info.hw.fs.addr_flags.persp_sample_ena || fragcoord_at_sample) &&
            !profile.supports_amd_shader_explicit_vertex_parameter &&
            profile.supports_fragment_shader_barycentric &&
            !info.hw.fs.single_sample_barycentric) {
            u32 raster = S().graphics_key.num_samples; // the depth's, at this point
            for (u32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
                const auto& col_buf = regs.color_buffers[cb];
                if (col_buf && regs.color_target_mask.GetMask(cb) != 0) {
                    raster = std::max<u32>(raster, col_buf.NumSamples());
                }
            }
            if (raster == 2 && instance.TakesSampleLocations(2)) {
                // NEO-GTS-513: where the table's slot is taken (a game AA mask, FIX-227's LDS
                // scratch), sample 0's entries go in the pixel shader's buffer offsets instead
                // (bits 7, 6 and 5; the translation and the draw check its 12 buffers at most).
                const bool table = instance.TakesSampleTable();
                const bool slot_free =
                    !info.hw.fs.quad_sample_mask && TessLdsEmulation(regs) == 0;
                if (table) {
                    info.hw.fs.mrtz_mask |= u8(
                        Shader::HwFragmentRuntimeInfo::MrtzSampleTable |
                        (slot_free ? u8{0} : Shader::HwFragmentRuntimeInfo::MrtzPixelRateFallback) |
                        (fragcoord_at_sample ? Shader::HwFragmentRuntimeInfo::MrtzFragCoordSample
                                             : u8{0}));
                }
                static std::atomic<u32> logged_slot{};
                static std::atomic<u32> logged_offsets{};
                static std::atomic<u32> logged_centre{};
                auto& logged = !table ? logged_centre : slot_free ? logged_slot : logged_offsets;
                if (logged.fetch_add(1, std::memory_order_relaxed) < 3) {
                    LOG_WARNING(Render_Vulkan,
                                "NEO-GTS-512: pixel shader at {:#x} (once per pixel, 2 samples): "
                                "{}{}",
                                regs.ps_program.Address<VAddr>(),
                                !table ? "at the centre (interpolation offsets out of range)"
                                : fragcoord_at_sample
                                    ? "inputs and FragCoord at the game's sample 0"
                                    : "inputs at the game's sample 0",
                                !table || slot_free ? ""
                                : info.hw.fs.quad_sample_mask
                                    ? " (NEO-GTS-513: in the buffer offsets, AA mask set)"
                                    : " (NEO-GTS-513: in the buffer offsets, hull shader LDS)");
                }
            }
        }
        SmoothMirror::ShaderRate(instance, regs, info.hw.fs); // FEAT-SGT-511
        const auto& cb0_blend = regs.blend_control[0];
        if (cb0_blend.enable) {
            info.hw.fs.dual_source_blending =
                LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.color_dst_factor) ||
                LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.color_src_factor);
            if (cb0_blend.separate_alpha_blend) {
                info.hw.fs.dual_source_blending |=
                    LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.alpha_dst_factor) ||
                    LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.alpha_src_factor);
            }
        } else {
            info.hw.fs.dual_source_blending = false;
        }
        info.hw.fs.dual_source_blending |= S().graphics_key.color_buffers[0].blend_swizzled_alpha ||
                                           S().graphics_key.color_buffers[0].blend_swizzled_factors;
        const auto& ps_inputs = regs.ps_inputs;
        for (u32 i = 0; i < regs.num_interp; i++) {
            info.hw.fs.inputs[i] = {
                .param_index = u8(ps_inputs[i].input_offset),
                .is_default = bool(ps_inputs[i].use_default),
                .is_flat = bool(ps_inputs[i].flat_shade),
                .default_value = u8(ps_inputs[i].default_value),
            };
        }
        for (u32 i = 0; i < Shader::MaxColorBuffers; i++) {
            info.hw.fs.color_buffers[i] = TranslationColorBuffer(
                S().graphics_key.color_buffers[i], profile.needs_unorm_fixup); // SHD-004
        }
        // Lowered user clip planes ride the same emulation path as guest-exported distances, so
        // the fragment side arms whenever the hardware vertex stage lowers them, keeping its input
        // locations in sync with the shifted vertex outputs.
        const bool lowers_user_clip_planes =
            regs.clipper_control.user_clip_plane_enable &&
            !regs.stage_enable.IsStageEnabled(static_cast<u32>(HwStage::Geometry));
        info.hw.fs.clip_distance_emulation =
            ((regs.vs_output_control.clip_distance_enable &&
              !regs.stage_enable.IsStageEnabled(static_cast<u32>(HwStage::Local))) ||
             lowers_user_clip_planes) &&
            profile.needs_clip_distance_emulation;
        // AMD-307: the vertex order check takes locations 30/31. The stage feeding the
        // rasterizer exports NumExports() parameters, at most two locations further on (clip
        // distances, layer), so the pixel shader reads the check only when those stay below 30;
        // the vertex side checks its own outputs the same way and then always writes it.
        info.hw.fs.vertex_order_check =
            profile.vertex_order_check && !IsTessEmulatedDraw() &&
            regs.vs_output_config.NumExports() + 2 <= 30; // OrderCheckRefLocation
        if (info.hw.fs.vertex_order_check) {
            if (const u8 location = CompactOrderLocation(regs); location != 0) {
                info.hw.fs.vertex_order_check = static_cast<u8>(location + 2); // PERF-SGT-126
            }
        }
        break;
    }
    case HwStage::Compute: {
        const auto& cs_pgm = liverpool->DrawCsRegs();
        info.props.num_user_data = cs_pgm.settings.num_user_regs;
        info.props.num_allocated_vgprs = cs_pgm.settings.num_vgprs * 4;
        info.props.fp_denorm_mode32 = cs_pgm.settings.fp_denorm_mode32;
        info.props.fp_denorm_mode16_64 = cs_pgm.settings.fp_denorm_mode64;
        info.props.fp_round_mode32 = cs_pgm.settings.fp_round_mode32;
        info.props.fp_round_mode16_64 = cs_pgm.settings.fp_round_mode64;
        info.hw.cs.workgroup_size = {cs_pgm.num_thread_x.full, cs_pgm.num_thread_y.full,
                                     cs_pgm.num_thread_z.full};
        info.hw.cs.tgid_enable = {cs_pgm.IsTgidEnabled(0), cs_pgm.IsTgidEnabled(1),
                                  cs_pgm.IsTgidEnabled(2)};
        info.hw.cs.shared_memory_size = cs_pgm.SharedMemSize();
        break;
    }
    default:
        break;
    }
    switch (l_stage) {
    case SwStage::Vertex:
        info.sw.vs.step_rate_0 = regs.vgt_instance_step_rate_0;
        info.sw.vs.step_rate_1 = regs.vgt_instance_step_rate_1;
        info.sw.vs.vertex_sgpr_offset = S().draw_indirect_params.vertex_sgpr_offset;
        info.sw.vs.instance_sgpr_offset = S().draw_indirect_params.instance_sgpr_offset;
        info.sw.vs.tess_emulated_primitive =
            regs.primitive_type == AmdGpu::PrimitiveType::RectList ||
            (regs.primitive_type == AmdGpu::PrimitiveType::QuadList && !QuadListAsTriangles());
        break;
    case SwStage::TessellationControl: {
        info.sw.tcs.num_input_control_points = regs.ls_hs_config.hs_input_control_points;
        info.sw.tcs.num_threads = regs.ls_hs_config.hs_output_control_points;
        info.sw.tcs.tess_type = regs.tess_config.type;
        info.sw.tcs.offchip_lds_enable = regs.hs_program.settings.oc_lds_en;
        info.sw.tcs.lds_emulation = u8(TessLdsEmulation(regs));
        info.sw.tcs.num_patches = u8(info.sw.tcs.lds_emulation ? regs.ls_hs_config.num_patches : 0);
        // DIAG-239 (port, diagnosis, SHADGT_DIAG_TCS_CONFIG): each new LS/HS configuration, 60
        // lines at most.
        if (static const bool diag = Common::DiagEnv("SHADGT_DIAG_TCS_CONFIG") != nullptr; diag) {
            static std::mutex seen_mutex;
            static std::vector<u32> seen;
            const u32 combo = u32(regs.ls_hs_config.num_patches) |
                              (u32(regs.ls_hs_config.hs_input_control_points) << 8) |
                              (u32(regs.ls_hs_config.hs_output_control_points) << 16);
            std::scoped_lock lock{seen_mutex};
            if (seen.size() < 60 && std::ranges::find(seen, combo) == seen.end()) {
                seen.push_back(combo);
                LOG_WARNING(Render_Vulkan, "DIAG-239: hs patches {} input cp {} output threads {} "
                            "offchip {} tess type {}",
                            u32(regs.ls_hs_config.num_patches),
                            u32(regs.ls_hs_config.hs_input_control_points),
                            u32(regs.ls_hs_config.hs_output_control_points),
                            u32(regs.hs_program.settings.oc_lds_en), u32(regs.tess_config.type));
            }
        }
        break;
    }
    case SwStage::TessellationEval: {
        info.sw.tes.tess_type = regs.tess_config.type;
        info.sw.tes.tess_topology = regs.tess_config.topology;
        info.sw.tes.tess_partitioning = regs.tess_config.partitioning;
        break;
    }
    default:
        break;
    }
    return info;
}

} // namespace Vulkan
