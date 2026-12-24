// REFACTOR-SGT-308: Rasterizer's dynamic state, markers and GPU thread queries, moved from vk_rasterizer.cpp.
#include "video_core/renderer_vulkan/vk_rasterizer_internal.h"
#ifdef RYTY_GPU
#include "video_core/renderer_vulkan/glass_motion.h"
#endif

#ifdef RYTY_GPU
#include "ryty_gpu/gt7_pause_backdrop.h"
#endif

namespace Vulkan {


void Rasterizer::UpdateDynamicState(const GraphicsPipeline* pipeline, const bool is_indexed,
                                    const bool quad_triangles) const {
    UpdateViewportScissorState();
    UpdateDepthStencilState();
    UpdatePrimitiveState(is_indexed, quad_triangles);
    UpdateRasterizationState(pipeline);
    UpdateColorBlendingState(pipeline);

    auto& dynamic_state = DynState(); // NAT-101
    dynamic_state.Commit(instance, scheduler.CommandBuffer());
}

void Rasterizer::UpdateChangedState(const GraphicsPipeline* pipeline, const bool is_indexed,
                                    const bool quad_triangles) const {
    using Versions = AmdGpu::RegVersions;
    const Versions* const versions =
        AmdGpu::StateVersionsOn() ? liverpool->DrawRegVersions() : nullptr;
    if (!versions) {
        UpdateViewportScissorState();
        UpdateDepthStencilState();
        UpdatePrimitiveState(is_indexed, quad_triangles);
        UpdateRasterizationState(pipeline);
        UpdateColorBlendingState(pipeline);
        return;
    }
    // The update functions and the setters of viewports and scissors clear a part's version, so a
    // part has one only while it holds what these registers give.
    auto& state = DynState();
    auto& made = state.made_from;
    const auto& now = versions->at;
    enum : u32 { Viewports = 1, DepthStencil = 2, Primitive = 4, Raster = 8, Blend = 16 };
    u32 kept = 0;
    bool plain_view = UiHires::Get().scale == 0.0f; // else they depend on more than registers
#ifdef RYTY_GPU
    plain_view = plain_view && !ctx->dlssNativeDraw;
#endif
    if (plain_view && made.viewports == now[Versions::Viewport]) {
        kept |= Viewports;
    } else {
        UpdateViewportScissorState();
        made.viewports = plain_view ? now[Versions::Viewport] : 0;
    }
    if (made.depth_stencil == now[Versions::DepthStencil]) {
        kept |= DepthStencil;
    } else {
        UpdateDepthStencilState();
        made.depth_stencil = now[Versions::DepthStencil];
    }
    if (made.primitive == now[Versions::Primitive] && made.quad_triangles == quad_triangles) {
        kept |= Primitive;
    } else {
        UpdatePrimitiveState(is_indexed, quad_triangles);
        made.primitive = now[Versions::Primitive];
        made.quad_triangles = quad_triangles;
    }
    const u32 samples = pipeline->SampleLocationSamples();
    if (made.raster == now[Versions::Raster] && made.samples == samples) {
        kept |= Raster;
    } else {
        UpdateRasterizationState(pipeline);
        made.raster = now[Versions::Raster];
        made.samples = samples;
    }
    const auto* fragment = pipeline->GetStages()[static_cast<u32>(Shader::SwStage::Fragment)];
    const u64 fragment_hash = fragment ? fragment->pgm_hash : 0;
    bool plain_blend = true;
#ifdef RYTY_GPU
    // GT7's pause picture: its blend constants depend on the pipeline and the target as well.
    // GFX-GT7-456: glass is asked for each draw (its motion mask, and the tints it notes).
    plain_blend = !Gt7PauseBackdrop::IsLibraryShader(fragment_hash, Gt7PauseBackdrop::FragmentHash) && !GlassMotion::Concerns(pipeline->GetGraphicsKey());
#endif
    if (plain_blend && made.blend == now[Versions::Blend] && made.fragment_hash == fragment_hash) {
        kept |= Blend; // but for what the pipeline and the draw's feedback give
        state.SetColorWriteMasks(pipeline->GetGraphicsKey().write_masks);
        state.SetAttachmentFeedbackLoopEnabled(ctx->attachment_feedback_loop);
    } else {
        UpdateColorBlendingState(pipeline);
        made.blend = now[Versions::Blend];
        made.fragment_hash = fragment_hash;
    }
    Native::MemoCount(Native::MemoStateKept, std::popcount(kept));
    Native::MemoCount(Native::MemoStateMade, 5 - std::popcount(kept));
    if (kept == 0 || !Native::g_setup_verify.load(std::memory_order_relaxed)) return;
    // The verify phase: made again, a kept part changes nothing (a setter marks what it changes).
    DynamicState again = state;
    std::memset(&again.dirty_state, 0, sizeof(again.dirty_state));
    const auto clean = again.dirty_state;
    DynamicState* const saved = t_dynamic_state;
    t_dynamic_state = &again;
    if (kept & Viewports) UpdateViewportScissorState();
    if (kept & DepthStencil) UpdateDepthStencilState();
    if (kept & Primitive) UpdatePrimitiveState(is_indexed, quad_triangles);
    if (kept & Raster) UpdateRasterizationState(pipeline);
    if (kept & Blend) UpdateColorBlendingState(pipeline);
    t_dynamic_state = saved;
    Native::MemoCount(Native::MemoStateVerified);
    if (std::memcmp(&again.dirty_state, &clean, sizeof(clean)) != 0) {
        Native::MemoCount(Native::MemoStateDiffered);
        static std::atomic<u32> logged{0};
        if (logged.fetch_add(1, std::memory_order_relaxed) < 20) {
            u32 dirty = 0;
            std::memcpy(&dirty, &again.dirty_state,
                        std::min(sizeof(dirty), sizeof(again.dirty_state)));
            LOG_WARNING(Render_Vulkan,
                        "FEAT-SGT-088: kept dynamic state is not what the registers give: parts "
                        "{:#x}, values {:#x}",
                        kept, dirty);
        }
    }
}

void Rasterizer::UpdateViewportScissorState() const {
    const auto& regs = liverpool->DrawRegs();

    const auto combined_scissor_value_tl = [](s16 scr, s16 win, s16 gen, s16 win_offset) {
        return std::max({scr, s16(win + win_offset), s16(gen + win_offset)});
    };
    const auto combined_scissor_value_br = [](s16 scr, s16 win, s16 gen, s16 win_offset) {
        return std::min({scr, s16(win + win_offset), s16(gen + win_offset)});
    };
    const bool enable_offset = !regs.window_scissor.window_offset_disable;

    AmdGpu::Scissor scsr{};
    scsr.top_left_x = combined_scissor_value_tl(
        regs.screen_scissor.top_left_x, s16(regs.window_scissor.top_left_x),
        s16(regs.generic_scissor.top_left_x),
        enable_offset ? regs.window_offset.window_x_offset : 0);
    scsr.top_left_y = combined_scissor_value_tl(
        regs.screen_scissor.top_left_y, s16(regs.window_scissor.top_left_y),
        s16(regs.generic_scissor.top_left_y),
        enable_offset ? regs.window_offset.window_y_offset : 0);
    scsr.bottom_right_x = combined_scissor_value_br(
        regs.screen_scissor.bottom_right_x, regs.window_scissor.bottom_right_x,
        regs.generic_scissor.bottom_right_x,
        enable_offset ? regs.window_offset.window_x_offset : 0);
    scsr.bottom_right_y = combined_scissor_value_br(
        regs.screen_scissor.bottom_right_y, regs.window_scissor.bottom_right_y,
        regs.generic_scissor.bottom_right_y,
        enable_offset ? regs.window_offset.window_y_offset : 0);

    boost::container::static_vector<vk::Viewport, AmdGpu::NUM_VIEWPORTS> viewports;
    boost::container::static_vector<vk::Rect2D, AmdGpu::NUM_VIEWPORTS> scissors;

    if (regs.polygon_control.enable_window_offset &&
        (regs.window_offset.window_x_offset != 0 || regs.window_offset.window_y_offset != 0)) {
        LOG_ERROR(Render_Vulkan,
                  "PA_SU_SC_MODE_CNTL.VTX_WINDOW_OFFSET_ENABLE support is not yet implemented.");
    }

    const auto& vp_ctl = regs.viewport_control;
    // FIX-SGT-124: the vertex shaders add the range's minimum (depth_min_offset.h).
    const bool depth_min_offset =
        DepthMinOffset(regs, instance.GetDriverID() == vk::DriverId::eAmdProprietary) != 0.f;
    for (u32 i = 0; i < AmdGpu::NUM_VIEWPORTS; i++) {
        const auto& vp = regs.viewports[i];
        const auto& vp_d = regs.viewport_depths[i];
        if (vp.xscale == 0) {
            continue;
        }

        const auto zoffset = vp_ctl.zoffset_enable ? vp.zoffset : 0.f;
        const auto zscale = vp_ctl.zscale_enable ? vp.zscale : 1.f;

        vk::Viewport viewport{};

        // https://gitlab.freedesktop.org/mesa/mesa/-/blob/209a0ed/src/amd/vulkan/radv_pipeline_graphics.c#L688-689
        // https://gitlab.freedesktop.org/mesa/mesa/-/blob/209a0ed/src/amd/vulkan/radv_cmd_buffer.c#L3103-3109
        // When the clip space is ranged [-1...1], the zoffset is centered.
        // By reversing the above viewport calculations, we get the following:
        if (regs.clipper_control.clip_space == AmdGpu::ClipSpace::MinusWToW) {
            viewport.minDepth = zoffset - zscale;
            viewport.maxDepth = zoffset + zscale;
        } else {
            viewport.minDepth = zoffset;
            viewport.maxDepth = zoffset + zscale;
        }

        if (depth_min_offset) {
            viewport.maxDepth -= viewport.minDepth;
            viewport.minDepth = 0.f;
        }

        if (!instance.IsDepthRangeUnrestrictedSupported()) {
            // Unrestricted depth range not supported by device. Restrict to valid range.
            viewport.minDepth = std::max(viewport.minDepth, 0.f);
            viewport.maxDepth = std::min(viewport.maxDepth, 1.f);
        }

        if (regs.primitive_type == AmdGpu::PrimitiveType::QuadList &&
            regs.depth_buffer.DepthValid() &&
            regs.depth_buffer.z_info.format == AmdGpu::DepthBuffer::ZFormat::Z32Float &&
            !regs.depth_shader_control.z_export_enable && !regs.polygon_control.NeedsBias()) {
            const auto far_depth =
                ReadOnlyFarDepthMax(viewport.minDepth, viewport.maxDepth, regs.depth_control);
            if (far_depth != viewport.maxDepth) {
                static const bool logged = [&] {
                    LOG_INFO(
                        Render_Vulkan,
                        "Applying read-only far-depth precision workaround: viewport=[{}, {}], "
                        "guest clamp=[{}, {}], scale={}, offset={}",
                        viewport.minDepth, viewport.maxDepth, vp_d.zmin, vp_d.zmax, zscale,
                        zoffset);
                    return true;
                }();
                viewport.maxDepth = far_depth;
            }
        }

        if (regs.IsClipDisabled()) {
            // In case if clipping is disabled we patch the shader to convert vertex position
            // from screen space coordinates to NDC by defining a render space as full hardware
            // window range [0..16383, 0..16383] and setting the viewport to its size.
            viewport.x = 0.f;
            viewport.y = 0.f;
            viewport.width = float(std::min<u32>(instance.GetMaxViewportWidth(), 16_KB));
            viewport.height = float(std::min<u32>(instance.GetMaxViewportHeight(), 16_KB));
        } else {
            const auto xoffset = vp_ctl.xoffset_enable ? vp.xoffset : 0.f;
            const auto xscale = vp_ctl.xscale_enable ? vp.xscale : 1.f;
            const auto yoffset = vp_ctl.yoffset_enable ? vp.yoffset : 0.f;
            const auto yscale = vp_ctl.yscale_enable ? vp.yscale : 1.f;

            viewport.x = xoffset - xscale;
            viewport.y = yoffset - yscale;
            viewport.width = xscale * 2.0f;
            viewport.height = yscale * 2.0f;
        }

        viewports.push_back(viewport);

        auto vp_scsr = scsr;
        if (regs.mode_control.vport_scissor_enable) {
            vp_scsr.top_left_x =
                std::max(vp_scsr.top_left_x, s16(regs.viewport_scissors[i].top_left_x));
            vp_scsr.top_left_y =
                std::max(vp_scsr.top_left_y, s16(regs.viewport_scissors[i].top_left_y));
            vp_scsr.bottom_right_x = std::min(AmdGpu::Scissor::Clamp(vp_scsr.bottom_right_x),
                                              regs.viewport_scissors[i].bottom_right_x);
            vp_scsr.bottom_right_y = std::min(AmdGpu::Scissor::Clamp(vp_scsr.bottom_right_y),
                                              regs.viewport_scissors[i].bottom_right_y);
        }
        // FEAT-SGT-189: GT7's race HUD clip, made for a 1920x1080 screen, at a smaller one.
        if (const auto& ui = UiHires::Get(); ui.scale != 0.0f && ui.widen_x_from) {
            if (u32(vp_scsr.bottom_right_x) == ui.widen_x_from) vp_scsr.bottom_right_x = s16(ui.widen_x_to);
            if (u32(vp_scsr.bottom_right_y) == ui.widen_y_from) vp_scsr.bottom_right_y = s16(ui.widen_y_to);
        }
        scissors.push_back({
            .offset = {vp_scsr.top_left_x, vp_scsr.top_left_y},
            .extent = {vp_scsr.GetWidth(), vp_scsr.GetHeight()},
        });
        UiHires::ScaleViewport(viewports.back(), scissors.back());
    }

    if (viewports.empty()) {
        // Vulkan requires providing at least one viewport.
        constexpr vk::Viewport empty_viewport = {
            .x = -1.0f,
            .y = -1.0f,
            .width = 1.0f,
            .height = 1.0f,
            .minDepth = 0.0f,
            .maxDepth = 1.0f,
        };
        constexpr vk::Rect2D empty_scissor = {
            .offset = {0, 0},
            .extent = {1, 1},
        };
        viewports.push_back(empty_viewport);
        scissors.push_back(empty_scissor);
    }

    auto& dynamic_state = DynState(); // NAT-101
#ifdef RYTY_GPU
    if (ctx->dlssNativeDraw) {
        temporalDlss.ScaleHud(g_prepared_frames.load(std::memory_order_relaxed),
            ctx->dlssNativeUid, viewports, scissors);
    }
#endif
    dynamic_state.SetViewports(viewports);
    dynamic_state.SetScissors(scissors);
}

void Rasterizer::UpdateDepthStencilState() const {
    const auto& regs = liverpool->DrawRegs();
    auto& dynamic_state = DynState(); // NAT-101
    dynamic_state.made_from.depth_stencil = 0; // FEAT-SGT-088

    const auto depth_test_enabled =
        regs.depth_control.depth_enable && regs.depth_buffer.DepthValid();
    dynamic_state.SetDepthTestEnabled(depth_test_enabled);
    if (depth_test_enabled) {
        dynamic_state.SetDepthWriteEnabled(regs.depth_control.depth_write_enable &&
                                           !regs.depth_render_control.depth_clear_enable);
        // DIAG-227 (diagnosis, SHADGT_DIAG_GEQUAL_ALWAYS=1): GREATER_EQUAL depth tests always pass
        // (whether the colour pass after a depth pre-pass fails its depth test).
        static const bool gequal_always = Common::DiagEnv("SHADGT_DIAG_GEQUAL_ALWAYS") != nullptr;
        auto op = LiverpoolToVK::CompareOp(regs.depth_control.depth_func);
        static const bool tess_always = Common::DiagEnv("SHADGT_DIAG_TESS_ALWAYS") != nullptr;
        if (tess_always && regs.stage_enable.hs_en) {
            op = vk::CompareOp::eAlways; // DIAG-227: tessellated draws only
        }
        if (gequal_always && op == vk::CompareOp::eGreaterOrEqual) {
            op = vk::CompareOp::eAlways;
        }
        // DIAG-GTS-445 (diagnosis, SHADGT_DIAG_LEQUAL_ALWAYS=1): LESS_EQUAL depth tests always pass
        // (whether a shader-object draw after a pipeline depth pre-pass fails its depth test).
        static const bool lequal_always = Common::DiagEnv("SHADGT_DIAG_LEQUAL_ALWAYS") != nullptr;
        if (lequal_always && op == vk::CompareOp::eLessOrEqual) {
            op = vk::CompareOp::eAlways;
        }
        dynamic_state.SetDepthCompareOp(op);
    }

    const auto depth_bounds_test_enabled = regs.depth_control.depth_bounds_enable;
    dynamic_state.SetDepthBoundsTestEnabled(depth_bounds_test_enabled);
    if (depth_bounds_test_enabled) {
        dynamic_state.SetDepthBounds(regs.depth_bounds_min, regs.depth_bounds_max);
    }

    // DIAG-228 (diagnosis, SHADGT_DIAG_NO_DEPTH_BIAS=1): no depth bias at all.
    static const bool no_bias = Common::DiagEnv("SHADGT_DIAG_NO_DEPTH_BIAS") != nullptr;
    // FIX-224: a tessellated draw tested GREATER(_EQUAL) or LESS(_EQUAL) against depth a depth
    // pre-pass wrote for the same surface from its plain triangles gets a small bias toward the
    // camera. GT7 draws the car's body once untessellated into depth and then tessellated in colour
    // with GREATER_EQUAL: close up, many of the tessellated sub-triangles came out a rounding error
    // behind the pre-pass and failed, leaving black patches with zero motion on the car in the race
    // start's close-ups. SHADGT_TESS_DEPTH_BIAS=<units of minimum resolvable depth>, 0 turns it off.
    static const float tess_bias = [] {
        const char* env = std::getenv("SHADGT_TESS_DEPTH_BIAS");
        return env && *env ? std::strtof(env, nullptr) : 0.0f; // off: a bias, not accuracy
    }();
    const auto func = regs.depth_control.depth_func;
    const bool toward_greater = func == AmdGpu::CompareFunc::Greater ||
                                func == AmdGpu::CompareFunc::GreaterEqual;
    const bool toward_less =
        func == AmdGpu::CompareFunc::Less || func == AmdGpu::CompareFunc::LessEqual;
    const bool tess_biased = tess_bias != 0.0f && regs.stage_enable.hs_en && depth_test_enabled &&
                             (toward_greater || toward_less);
    const auto depth_bias_enabled =
        (regs.polygon_control.NeedsBias() && !no_bias) || tess_biased;
    dynamic_state.SetDepthBiasEnabled(depth_bias_enabled);
    if (depth_bias_enabled) {
        const bool own = regs.polygon_control.NeedsBias() && !no_bias;
        const bool front = regs.polygon_control.enable_polygon_offset_front;
        const float extra = tess_biased ? (toward_greater ? tess_bias : -tess_bias) : 0.0f;
        dynamic_state.SetDepthBias(
            (own ? (front ? regs.poly_offset.front_offset : regs.poly_offset.back_offset) : 0.0f) +
                extra,
            own ? float(regs.poly_offset.depth_bias) : 0.0f,
            own ? (front ? regs.poly_offset.front_scale : regs.poly_offset.back_scale) / 16.f
                : 0.0f);
    }

    const auto stencil_test_enabled =
        regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid();
    dynamic_state.SetStencilTestEnabled(stencil_test_enabled);
    if (stencil_test_enabled) {
        const StencilOps front_ops{
            .fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_fail_front),
            .pass_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zpass_front),
            .depth_fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zfail_front),
            .compare_op = LiverpoolToVK::CompareOp(regs.depth_control.stencil_ref_func),
        };
        const StencilOps back_ops = regs.depth_control.backface_enable ? StencilOps{
            .fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_fail_back),
            .pass_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zpass_back),
            .depth_fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zfail_back),
            .compare_op = LiverpoolToVK::CompareOp(regs.depth_control.stencil_bf_func),
        } : front_ops;
        dynamic_state.SetStencilOps(front_ops, back_ops);

        const bool stencil_clear = regs.depth_render_control.stencil_clear_enable;
        const auto front = regs.stencil_ref_front;
        const auto back =
            regs.depth_control.backface_enable ? regs.stencil_ref_back : regs.stencil_ref_front;
        const auto& sc = regs.stencil_control;
        const auto depth_compare = !depth_test_enabled ? AmdGpu::CompareFunc::Always
                                   : regs.depth_control.depth_bounds_enable
                                       ? AmdGpu::CompareFunc::Less
                                       : regs.depth_control.depth_func;
        const auto front_ref = ResolveStencilReference(
            sc.stencil_fail_front, sc.stencil_zpass_front, sc.stencil_zfail_front,
            regs.depth_control.stencil_ref_func, front, depth_compare);
        const auto back_ref =
            regs.depth_control.backface_enable
                ? ResolveStencilReference(sc.stencil_fail_back, sc.stencil_zpass_back,
                                          sc.stencil_zfail_back, regs.depth_control.stencil_bf_func,
                                          back, depth_compare)
                : front_ref;
        if (!front_ref.exact || !back_ref.exact) {
            LOG_WARNING(Render_Vulkan,
                        "Stencil operations require conflicting references: front test={} op={} "
                        "selected={}, back test={} op={} selected={}",
                        front.stencil_test_val, front.stencil_op_val, front_ref.value,
                        back.stencil_test_val, back.stencil_op_val, back_ref.value);
        }
        dynamic_state.SetStencilReferences(front_ref.value, back_ref.value);
        dynamic_state.SetStencilWriteMasks(!stencil_clear ? front.stencil_write_mask : 0U,
                                           !stencil_clear ? back.stencil_write_mask : 0U);
        dynamic_state.SetStencilCompareMasks(front.stencil_mask, back.stencil_mask);
    }
}

void Rasterizer::UpdatePrimitiveState(const bool is_indexed, const bool quad_triangles) const {
    const auto& regs = liverpool->DrawRegs();
    auto& dynamic_state = DynState(); // NAT-101
    dynamic_state.made_from.primitive = 0; // FEAT-SGT-088

    const auto is_list_topology = [](const AmdGpu::PrimitiveType type) {
        const auto topology = LiverpoolToVK::PrimitiveType(type);
        return topology == vk::PrimitiveTopology::ePointList ||
               topology == vk::PrimitiveTopology::eLineList ||
               topology == vk::PrimitiveTopology::eTriangleList ||
               topology == vk::PrimitiveTopology::eLineListWithAdjacency ||
               topology == vk::PrimitiveTopology::eTriangleListWithAdjacency;
    };
    const auto is_patch_list_topology = [](const AmdGpu::PrimitiveType type) {
        // Quad and rect lists are emulated using tessellation.
        return type == AmdGpu::PrimitiveType::PatchPrimitive ||
               type == AmdGpu::PrimitiveType::QuadList || type == AmdGpu::PrimitiveType::RectList;
    };

    // PERF-028: generated quad indices have their restarts already applied.
    const auto prim_restart =
        !quad_triangles && (regs.enable_primitive_restart & 1) != 0 &&
        (instance.IsListRestartSupported() || !is_list_topology(regs.primitive_type)) &&
        (instance.IsPatchListRestartSupported() || !is_patch_list_topology(regs.primitive_type));
    ASSERT_MSG(!is_indexed || !prim_restart || regs.primitive_restart_index == 0xFFFF ||
                   regs.primitive_restart_index == 0xFFFFFFFF,
               "Primitive restart index other than -1 is not supported yet");

    const auto cull_mode = LiverpoolToVK::IsPrimitiveCulled(regs.primitive_type)
                               ? LiverpoolToVK::CullMode(regs.polygon_control.CullingMode())
                               : vk::CullModeFlagBits::eNone;
    const auto front_face = LiverpoolToVK::FrontFace(regs.polygon_control.front_face);

    dynamic_state.SetPrimitiveRestartEnabled(prim_restart);
    dynamic_state.SetRasterizerDiscardEnabled(regs.clipper_control.dx_rasterization_kill);
    dynamic_state.SetCullMode(cull_mode);
    dynamic_state.SetFrontFace(front_face);
}

void Rasterizer::UpdateRasterizationState(const GraphicsPipeline* pipeline) const {
    const auto& regs = liverpool->DrawRegs();
    auto& dynamic_state = DynState(); // NAT-101
    dynamic_state.made_from.raster = 0; // FEAT-SGT-088
    dynamic_state.SetLineWidth(regs.line_control.Width());
    dynamic_state.SetSampleLocations(SampleLocationPattern(pipeline)); // NEO-GTS-508
}

SampleLocations::Pattern Rasterizer::SampleLocationPattern(const GraphicsPipeline* pipeline,
                                                           SampleLocations::Why* why) const {
    // NEO-GTS-508: PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y0..X1Y1 (DIAG-GTS-507's decoding), for a
    // pipeline with the dynamic sample-locations state; none for the others.
    const u32 samples = pipeline ? pipeline->SampleLocationSamples() : 0;
    if (samples == 0) {
        return {};
    }
    constexpr u32 kLocs = 0xA2FE;
    const auto& regs = liverpool->DrawRegs();
    std::array<u32, 16> locs;
    for (u32 i = 0; i < locs.size(); ++i) {
        locs[i] = regs.reg_array[kLocs + i];
    }
    return SampleLocations::FromRegisters(locs, regs.aa_config.NumSamples(), samples,
                                          instance.HasSampleLocationQuadGrid(samples), why);
}

void Rasterizer::UpdateColorBlendingState(const GraphicsPipeline* pipeline) const {
    const auto& regs = liverpool->DrawRegs();
    auto& dynamic_state = DynState(); // NAT-101
    dynamic_state.made_from.blend = 0; // FEAT-SGT-088
#ifdef RYTY_GPU
    const auto* fragment = pipeline->GetStages()[static_cast<u32>(Shader::SwStage::Fragment)];
    const u64 fragment_hash = fragment ? fragment->pgm_hash : 0;
    if (Gt7PauseBackdrop::IsLibraryShader(fragment_hash, Gt7PauseBackdrop::FragmentHash) &&
        (!regs.blend_control[0].enable || regs.color_buffers[0].info.blend_bypass) &&
        pipeline->GetGraphicsKey().blend_controls[0] == Gt7PauseBackdrop::AttenuateColor()) {
        dynamic_state.SetBlendConstants({1.0f, 1.0f, 1.0f, 1.0f});
    } else {
        dynamic_state.SetBlendConstants(RytyGhost::BlendConstantsForDraw(regs, fragment_hash));
    }
#else
    dynamic_state.SetBlendConstants(regs.blend_constants);
#endif
    auto masks = pipeline->GetGraphicsKey().write_masks;
#ifdef RYTY_GPU
    if (GlassMotion::Leaves(pipeline->GetGraphicsKey(), regs)) masks[1] = {}; // GFX-GT7-456
#endif
    dynamic_state.SetColorWriteMasks(masks);
    dynamic_state.SetAttachmentFeedbackLoopEnabled(ctx->attachment_feedback_loop);
}

void Rasterizer::ScopeMarkerBegin(const std::string_view& str, bool from_guest) {
#ifndef NDEBUG
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.beginDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
    });
#endif
}

void Rasterizer::ScopeMarkerEnd(bool from_guest) {
#ifndef NDEBUG
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.endDebugUtilsLabelEXT();
#endif
}

void Rasterizer::ScopedMarkerInsert(const std::string_view& str, bool from_guest) {
#ifndef NDEBUG
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.insertDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
    });
#endif
}

void Rasterizer::ScopedMarkerInsertColor(const std::string_view& str, const u32 color,
                                         bool from_guest) {
#ifndef NDEBUG
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.insertDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
        .color = std::array<f32, 4>(
            {(f32)((color >> 16) & 0xff) / 255.0f, (f32)((color >> 8) & 0xff) / 255.0f,
             (f32)(color & 0xff) / 255.0f, (f32)((color >> 24) & 0xff) / 255.0f})});
#endif
}

bool Rasterizer::IsGpuThread() const {
    return liverpool->IsGpuThread(std::this_thread::get_id());
}

bool Rasterizer::CommandThreadFaultIsUrgent() {
    return liverpool->CommandThreadFaultIsUrgent();
}

void Rasterizer::OnGpuThreadFault() {
    liverpool->OnGpuThreadFault();
}

#ifdef __linux__
bool Rasterizer::IsGpuThreadTid(u32 tid) const {
    return liverpool->IsGpuThreadTid(tid);
}
#endif

std::thread::id Rasterizer::GetGpuCommandProcessorThread() {
    return liverpool->GetGpuCommandProcessorThread();
}

#ifdef __linux__
u32 Rasterizer::GetGpuCommandProcessorThreadId() {
    return liverpool->GetGpuCommandProcessorThreadId();
}
#endif

} // namespace Vulkan
