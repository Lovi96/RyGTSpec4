// REFACTOR-SGT-308: Rasterizer's pipeline acquisition and render state, moved from vk_rasterizer.cpp.
#include "video_core/renderer_vulkan/vk_rasterizer_internal.h"

namespace Vulkan {


// PERF-415: the recorder looked every draw's pipeline up under the exclusive lookup lock, even
// when it was long built. Since GT7-PREP, four prepare workers look a pipeline up for each
// prepared draw under the shared lock, and NAT-031's readers step aside while a writer waits:
// on GT Sport's transmission screen with a car of many draws, the recorder and the workers spent
// most of their lookups taking, waiting for and handing over the lock (the recorder's lookups
// ~60% of its draw recording once the command ring stopped sleeping). A pipeline already built
// is now found as the job threads find theirs (LookupBuiltPipeline: nothing translated, built or
// waited for), under the shared lock. The full lookup still runs on a miss, while stored
// pipelines wait to be installed, and every SHADGT_RECORDER_SHARED_LOOKUP-th lookup (default 8)
// so its other work (read-ahead builds, PERF-034) goes on; 0 or 1: every lookup is the full one.
const GraphicsPipeline* Rasterizer::AcquireBuiltPipelineShared(
    const DrawIndirectParams& params, std::shared_ptr<const void>* owner) {
    static const u32 every = [] {
        const char* env = std::getenv("SHADGT_RECORDER_SHARED_LOOKUP");
        return env && *env ? static_cast<u32>(std::strtoul(env, nullptr, 10)) : 8u;
    }();
    // FEAT-SGT-079 (free7): a draw without `mutex` (FREE_DEPTH 1) does not take the full lookup's
    // turn: its upkeep (read-ahead builds, catch-up, prewarm installs) can change the shared cache
    // and take `mutex` under the lookup lock, against the order. The draws holding `mutex` and the
    // command thread's selection keep it going; a miss and a pending prewarm still go the full way.
    const bool skip_turn = Native::LockTime::FreeLock::Unlocked() && Native::LockTime::FreeDepth() >= 1;
    if (every <= 1) {
        return nullptr;
    }
    // FEAT-SGT-079 (free49, SHADGT_LOOKUP_SLOTS=1): a draw that skips the turn does not move the shared count
    // (its answer is not used).
    const bool slots = LookupLock::SlotsOn();
    const bool full_turn =
        !(slots && skip_turn) && shared_lookup_turn.fetch_add(1, std::memory_order_relaxed) % every == 0;
    if ((full_turn && !skip_turn) || pipeline_cache.PrewarmPending()) {
        return nullptr;
    }
    std::array<SelectedStage, Shader::MaxStageTypes> stages{};
    const GraphicsPipeline* pipeline;
    std::shared_ptr<const void> keepalive;
    {
        Native::LockTime::WhereScope where_lookup{Native::LockTime::AtLookupWait, 5}; // FEAT-SGT-079 (free19): shared
        std::shared_lock lk{pipeline_cache.LookupMutex()};
        Native::LockTime::SetWhere(Native::LockTime::AtLookupHeld, 5); // the scope above restores the word
        pipeline = pipeline_cache.LookupBuiltPipeline(params);
        if (!pipeline) {
            return nullptr;
        }
        keepalive = pipeline_cache.KeepAlive(pipeline);
        // As InstallPrepared: the lookup's own copies of the infos, with this draw's user data.
        const auto& infos = PipelineCache::JobInfos();
        for (u32 stage = 0; stage < Shader::MaxStageTypes; ++stage) {
            auto& selected = stages[stage];
            const Shader::Info* info = stage < infos.size() ? infos[stage] : nullptr;
            selected.present = info != nullptr;
            if (!info) {
                continue;
            }
            selected.pgm_base = info->pgm_base;
            selected.num_user_data = static_cast<u32>(info->user_data.size());
            ASSERT(selected.num_user_data <= selected.user_data.size());
            std::ranges::copy(info->user_data, selected.user_data.begin());
            selected.flattened = info->flattened_ud_buf;
        }
    }
    // Not validated, as the full lookup's stages: the sharps are read again here.
    if (!InstallDrawStages(pipeline, stages, false)) {
        return nullptr;
    }
    if (slots) { // free49: this thread's count, added every 64th (a report's count, CountSharedLookups)
        static thread_local u32 t_draws = 0;
        if (++t_draws == 64) {
            shared_lookup_draws.fetch_add(t_draws, std::memory_order_relaxed);
            t_draws = 0;
        }
    } else {
        shared_lookup_draws.fetch_add(1, std::memory_order_relaxed);
    }
    Native::LockTime::Count(Native::LockTime::g_pipe_path[1]); // FEAT-SGT-079 (free49)
    if (owner) {
        *owner = std::move(keepalive);
    }
    return pipeline;
}

void Rasterizer::CountSharedLookups() {
    if (const u32 draws = shared_lookup_draws.exchange(0, std::memory_order_relaxed)) {
        pipeline_cache.NoteDrawsWithoutLookup(draws);
    }
}

const GraphicsPipeline* Rasterizer::AcquireGraphicsPipeline(const DrawIndirectParams& params,
                                                            bool selected_allowed,
                                                            std::shared_ptr<const void>* owner) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::PipelineLookup}; // DIAG-SGT-023
    if (owner) owner->reset();
    Rec().pixel_run = 0; // FEAT-SGT-094
    if (!SelectsPipelinesAhead()) {
        // A cached pipeline may still point at a per-race shadow. Reinstall a
        // recorder-owned stage from the current lookup after leaving race mode.
        if (const GraphicsPipeline* built = AcquireBuiltPipelineShared(params, owner)) {
            return built; // PERF-415
        }
        Native::LockTime::NoteFreeRead(Native::LockTime::FreePipelineFull); // FEAT-SGT-079 (free1)
        std::array<SelectedStage, Shader::MaxStageTypes> stages{};
        const GraphicsPipeline* pipeline;
        {
            Native::LockTime::WhereScope where_lookup{Native::LockTime::AtLookupWait, 3}; // FEAT-SGT-079 (free19)
            std::unique_lock lk{pipeline_cache.LookupMutex()};
            Native::LockTime::SetWhere(Native::LockTime::AtLookupHeld, 3);
            CountSharedLookups();
            pipeline = pipeline_cache.GetGraphicsPipelineUnlocked(params, lk);
            if (!pipeline) return nullptr;
            if (owner) *owner = pipeline_cache.KeepAlive(pipeline);
            CopySelectedStages(stages);
        }
        if (!InstallDrawStages(pipeline, stages, false)) { if (owner) owner->reset(); return nullptr; }
        return pipeline;
    }
#ifndef NDEBUG
    auto& stats = select_stats;
    const auto now = std::chrono::steady_clock::now();
    if (now - stats.since >= std::chrono::seconds{2}) {
        if (stats.ahead + stats.compute_ahead + stats.mismatched + stats.recorder != 0) {
            LOG_WARNING(Render_Vulkan,
                        "PERF-047 pipelines in {:.1f} s: {} selected on the command thread "
                        "(PERF-055: {} of them compute), {} selected again here (memory "
                        "changed), {} selected here (quad lists, indirect draws); {} checked "
                        "against a selection here, {} differed",
                        std::chrono::duration<double>(now - stats.since).count(),
                        stats.ahead + stats.compute_ahead, stats.compute_ahead, stats.mismatched,
                        stats.recorder, stats.verified, stats.verify_failed);
        }
        if (plan_stats.used + plan_stats.redone + plan_stats.mismatched != 0) {
            LOG_WARNING(Render_Vulkan,
                        "PERF-067 buffer stage in 2.0 s: {} shader buffers obtained ahead and "
                        "used, {} obtained again here (an image appeared over them), {} plans "
                        "left for a different binding; plans stopped: watched shader {}, sharp "
                        "{}, written {}, buffer {} (texel read {}, image {}, stream ring {}, arena {}, "
                        "residency {}, staging {})",
                        plan_stats.used, plan_stats.redone, plan_stats.mismatched,
                        plan_refusals[0].exchange(0), plan_refusals[1].exchange(0),
                        plan_refusals[3].exchange(0), plan_refusals[2].exchange(0), buffer_cache.ahead_refusals[0].exchange(0),
                        buffer_cache.ahead_refusals[1].exchange(0),
                        buffer_cache.ahead_refusals[2].exchange(0),
                        buffer_cache.ahead_refusals[3].exchange(0),
                        buffer_cache.ahead_refusals[4].exchange(0),
                        buffer_cache.ahead_refusals[5].exchange(0));
            plan_stats = {};
        }
        stats = {};
        stats.since = now;
    }
#endif
    // PERF-068: a quad list's selection holds both of its pipelines.
    SelectedPipeline* const selected_pipeline = Rec().selected_pipeline;
    const bool quad_selection = selected_pipeline && selected_pipeline->is_quad_list;
    if (selected_pipeline && CanUseDrawSelection(
            selected_pipeline->indirect, quad_selection, selected_pipeline->vertex_sgpr_offset,
            selected_pipeline->instance_sgpr_offset, params.is_indirect,
            params.vertex_sgpr_offset, params.instance_sgpr_offset, selected_allowed)) {
        const bool tess = quad_selection && params.tessellate_quads;
        const auto* pipeline =
            tess ? selected_pipeline->quad_tess_pipeline : selected_pipeline->pipeline;
        const auto& selected_owner = selected_pipeline->keepalive[tess ? 2 : 0];
        if (!pipeline) {
#ifndef NDEBUG
            ++stats.ahead;
#endif
            return nullptr;
        }
        if (PipelineOwnerMatches(pipeline, selected_owner) && InstallDrawStages(pipeline,
                              tess ? selected_pipeline->quad_tess_stages : selected_pipeline->stages,
                              true)) {
#ifndef NDEBUG
            ++stats.ahead;
#endif
            // Every 64th selection is checked against one made here, from the recorder's
            // registers and memory; a difference is reported and this one used.
            static const bool verify = !Common::LeanRun();
            // PERF-063: not for captured work; the game may have rewritten the memory.
            // FEAT-SGT-079 (free7): nor in a draw without `mutex` (the full lookup under the lookup
            // lock could take `mutex` there, against the order).
            if (!verify || Rec().read_capture || Native::LockTime::FreeLock::Unlocked() ||
                ++select_verify_count % 64 != 0) {
                Native::LockTime::Count(Native::LockTime::g_pipe_path[0]); // FEAT-SGT-079 (free49)
                if (owner) *owner = selected_owner;
                return pipeline;
            }
#ifndef NDEBUG
            ++stats.verified;
#endif
            std::array<SelectedStage, Shader::MaxStageTypes> own{};
            const GraphicsPipeline* own_pipeline;
            {
                // FIX-077: skipped while the command thread holds the lock, as for compute.
                std::unique_lock lk{pipeline_cache.LookupMutex(), std::try_to_lock};
                if (!lk.owns_lock()) {
                    if (owner) *owner = selected_owner;
                    return pipeline;
                }
                own_pipeline = pipeline_cache.GetGraphicsPipeline(params);
                if (own_pipeline) {
                    if (owner) *owner = pipeline_cache.KeepAlive(own_pipeline);
                    CopySelectedStages(own);
                }
            }
            if (own_pipeline == pipeline) {
                return pipeline;
            }
#ifndef NDEBUG
            ++stats.verify_failed;
#endif
            static u32 reports = 0;
            if (reports++ < 20) {
                LOG_ERROR(Render_Vulkan,
                          "PERF-047: pipeline selected on the command thread ({:#x}) differs from "
                          "the one selected here ({:#x})",
                          std::hash<GraphicsPipelineKey>{}(pipeline->GetGraphicsKey()),
                          own_pipeline ? std::hash<GraphicsPipelineKey>{}(
                                             own_pipeline->GetGraphicsKey())
                                       : 0);
            }
            if (own_pipeline) {
                InstallDrawStages(own_pipeline, own, false);
            }
            return own_pipeline;
        }
        // The user data now leads to other sharps than the selection read (memory written in
        // between): select here, from what the recorder sees.
#ifndef NDEBUG
        ++stats.mismatched;
#endif
    } else {
#ifndef NDEBUG
        ++stats.recorder;
#endif
    }
    if (const GraphicsPipeline* built = AcquireBuiltPipelineShared(params, owner)) {
        return built; // PERF-415
    }
    Native::LockTime::NoteFreeRead(Native::LockTime::FreePipelineFull); // FEAT-SGT-079 (free1)
    Native::LockTime::Count(Native::LockTime::g_pipe_path[2]); // FEAT-SGT-079 (free49)
    std::array<SelectedStage, Shader::MaxStageTypes> stages{};
    const GraphicsPipeline* pipeline;
    {
        Native::LockTime::WhereScope where_lookup{Native::LockTime::AtLookupWait, 4}; // FEAT-SGT-079 (free19)
        std::unique_lock lk{pipeline_cache.LookupMutex()};
        Native::LockTime::SetWhere(Native::LockTime::AtLookupHeld, 4);
        CountSharedLookups();
        pipeline = pipeline_cache.GetGraphicsPipelineUnlocked(params, lk);
        if (!pipeline) {
            return nullptr;
        }
        if (owner) *owner = pipeline_cache.KeepAlive(pipeline);
        CopySelectedStages(stages);
    }
    if (!InstallDrawStages(pipeline, stages, false)) {
        if (owner) owner->reset();
        return nullptr;
    }
    return pipeline;
}

const GraphicsPipeline* Rasterizer::AcquireGraphicsPipelineWaiting(
    const DrawIndirectParams& params, std::chrono::steady_clock::time_point deadline,
    std::shared_ptr<const void>* owner) {
    if (owner) owner->reset();
    const bool bounded = deadline != std::chrono::steady_clock::time_point::max(); // FIX-GT7-109
    std::array<SelectedStage, Shader::MaxStageTypes> stages{};
    const GraphicsPipeline* pipeline = nullptr;
    // PERF-GT7-020: the draw's shaders are waited for under the lookup lock as before, its
    // pipeline without it (built here when no worker took it yet), so the command thread goes
    // on selecting the next draws' pipelines and their builds start meanwhile. With the lock
    // held, a new track's first race built its one-off targets' pipelines one after the other
    // (171 draws, ~390 ms each with a cold driver cache): a 68 s stop. SHADGT_ONE_OFF_UNLOCKED=0
    // waits as before.
    static const bool unlocked = [] {
        const char* env = std::getenv("SHADGT_ONE_OFF_UNLOCKED");
        return !(env && env[0] == '0');
    }();
    // PERF-GT7-036: its shaders too: waited for under the lock, the command thread could not
    // select the next draws (nor queue their shaders and builds) meanwhile, so a new track's
    // first corner waited for each draw's translations one after the other (45 draws, ~11 ms
    // each: frames of 400-900 ms). A draw takes a round per stage it lacks, and one for its
    // pipeline. SHADGT_ONE_OFF_SHADERS_UNLOCKED=0: under the lock, as before.
    static const bool shaders_unlocked = [] {
        const char* env = std::getenv("SHADGT_ONE_OFF_SHADERS_UNLOCKED");
        return !(env && env[0] == '0');
    }();
    bool found = false;
    for (u32 round = 0; unlocked && round < 8; ++round) {
        decltype(pipeline_cache.TakeSkippedBuild()) build;
        std::function<bool(std::chrono::steady_clock::time_point)> shader_wait; // FIX-GT7-109
        {
            std::scoped_lock lk{pipeline_cache.LookupMutex()};
            pipeline_cache.SetWaitForShaders(true);
            pipeline_cache.SetShadersUnlocked(shaders_unlocked);
            pipeline = pipeline_cache.GetGraphicsPipeline(params);
            pipeline_cache.SetShadersUnlocked(false);
            pipeline_cache.SetWaitForShaders(false);
            if (pipeline) {
                // As AcquireGraphicsPipeline: the recorder keeps the pipeline alive and always
                // reinstalls its stages from this lookup (a cached pipeline may still point at a
                // per-race shadow).
                if (owner) *owner = pipeline_cache.KeepAlive(pipeline);
                CopySelectedStages(stages);
                found = true;
            } else {
                build = pipeline_cache.TakeSkippedBuild();
            }
            shader_wait = pipeline_cache.TakeShaderWait();
        }
        if (found) {
            break;
        }
        if (shader_wait) {
            if (!shader_wait(deadline)) {
                return nullptr; // FIX-GT7-109
            }
            continue;
        }
        if (!build) {
            break;
        }
        if (!pipeline_cache.FinishBuildUnlocked(build, deadline)) {
            return nullptr; // FIX-GT7-109
        }
    }
    if (!found && bounded && unlocked) {
        // FIX-GT7-109: never a wait without a deadline in play. (SHADGT_ONE_OFF_UNLOCKED=0 waits
        // under the lock as before, deadline or not: it never skipped a one-off draw.)
        return nullptr;
    }
    if (!found) {
        std::scoped_lock lk{pipeline_cache.LookupMutex()};
        pipeline_cache.SetForceWait(true);
        pipeline = pipeline_cache.GetGraphicsPipeline(params);
        pipeline_cache.SetForceWait(false);
        if (!pipeline) {
            return nullptr;
        }
        if (owner) *owner = pipeline_cache.KeepAlive(pipeline);
        CopySelectedStages(stages);
    }
    if (!InstallDrawStages(pipeline, stages, false)) {
        if (owner) owner->reset();
        return nullptr;
    }
    return pipeline;
}

void Rasterizer::PrepareRenderState(const GraphicsPipeline* pipeline) {
    // Prefetch render targets to handle overlaps with bound textures (e.g. mipgen)
    const auto& key = pipeline->GetGraphicsKey();
    const auto& regs = liverpool->DrawRegs();
    if (regs.color_control.degamma_enable) {
        LOG_WARNING(Render_Vulkan, "Color buffers require gamma correction");
    }

    const bool skip_cb_binding =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;
    for (s32 cb = 0; cb < std::bit_width(key.mrt_mask); ++cb) {
        auto& [image_id, desc] = ctx->cb_descs[cb];
        const auto& col_buf = regs.color_buffers[cb];
        const u32 target_mask = regs.color_target_mask.GetMask(cb);
        if (skip_cb_binding || !col_buf || !target_mask || (key.mrt_mask & (1 << cb)) == 0) {
            image_id = {};
            continue;
        }
        const auto& hint = liverpool->DrawCbExtent(cb);
        std::construct_at(&desc, col_buf, hint);
        image_id = ctx->bound_images.emplace_back(texture_cache.FindImage(desc));
        auto& image = texture_cache.GetImage(image_id);
        image.binding.is_target = 1u;
    }

    if ((regs.depth_control.depth_enable && regs.depth_buffer.DepthValid()) ||
        (regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid())) {
        const auto htile_address = regs.depth_htile_data_base.GetAddress();
        const auto& hint = liverpool->DrawDbExtent();
        auto& [image_id, desc] = ctx->db_desc;
        std::construct_at(&desc, regs.depth_buffer, regs.depth_view, regs.depth_control,
                          htile_address, hint);
        image_id = ctx->bound_images.emplace_back(texture_cache.FindImage(desc));
        auto& image = texture_cache.GetImage(image_id);
        image.binding.is_target = 1u;
    } else {
        ctx->db_desc.first = {};
    }
    // DIAG-116 (SHADGT_DIAG_PASSES=1): draws per render pass (color target 0 and depth target,
    // with their sizes), every 4 s: where a frame's draws go.
    static const bool diag_passes = [] {
        const char* env = Common::DiagEnv("SHADGT_DIAG_PASSES");
        return env && (env[0] == '1' || env[0] == '2');
    }();
    if (diag_passes) {
        struct PassStats {
            u64 draws{};
            u64 first_seen{};
            u32 cb_w{}, cb_h{}, db_w{}, db_h{};
            u32 cbs{};
        };
        static std::unordered_map<u64, PassStats> passes;
        static u64 sequence = 0;
        static auto window = std::chrono::steady_clock::now();
        static u64 frames_at_start = DebugState.GetFrameNum();
        VAddr cb_addr = 0, db_addr = 0;
        u32 cb_w = 0, cb_h = 0, db_w = 0, db_h = 0, cbs = 0;
        for (s32 cb = 0; cb < std::bit_width(key.mrt_mask); ++cb) {
            if (ctx->cb_descs[cb].image_id) {
                const auto& info = texture_cache.GetImage(ctx->cb_descs[cb].image_id).info;
                if (cbs++ == 0) {
                    cb_addr = info.guest_address;
                    cb_w = info.size.width;
                    cb_h = info.size.height;
                }
            }
        }
        if (ctx->db_desc.first) {
            const auto& info = texture_cache.GetImage(ctx->db_desc.first).info;
            db_addr = info.guest_address;
            db_w = info.size.width;
            db_h = info.size.height;
        }
        // Once, 230 s in: the color targets of the other passes are written to user\log
        // (pass_<w>x<h>_<format>.bin) when the main view starts drawing again.
        static std::unordered_map<u64, VideoCore::ImageId> to_dump;
        static bool dumped = false;
        static const auto dump_start = std::chrono::steady_clock::now();
        static const bool dump_passes = Common::DiagEnv("SHADGT_DIAG_PASSES")[0] == '2';
        static bool cleared = !dump_passes;
        if (!cleared && std::chrono::steady_clock::now() - dump_start > std::chrono::seconds{229}) {
            cleared = true; // only targets of the last second before the dump
            to_dump.clear();
        }
        if (dump_passes && !dumped && cleared && cbs != 0 && !(cb_w == 1920 && cb_h == 1080)) {
            to_dump[(u64(cb_w) << 32) | cb_h] = ctx->cb_descs[0].image_id;
        }
        if (dump_passes && !dumped && cb_w == 1920 && cb_h == 1080 && !to_dump.empty() &&
            std::chrono::steady_clock::now() - dump_start > std::chrono::seconds{230}) {
            dumped = true;
            const auto dir = Common::FS::GetUserPath(Common::FS::PathType::LogDir);
            for (const auto& [size_key, id] : to_dump) {
                if (!id) {
                    continue;
                }
                const auto& info = texture_cache.GetImage(id).info;
                LOG_WARNING(Render_Vulkan, "DIAG-116: pass target {}x{} -> image {}x{} {} {} bits depth {}",
                            size_key >> 32, size_key & 0xffffffff, info.size.width, info.size.height,
                            vk::to_string(info.pixel_format), info.num_bits, info.props.is_depth);
                texture_cache.DumpImage(
                    id, dir / fmt::format("pass_{}x{}_{}_{}bit.bin", info.size.width,
                                          info.size.height, vk::to_string(info.pixel_format),
                                          info.num_bits));
            }
            LOG_WARNING(Render_Vulkan, "DIAG-116: dumped {} pass targets", to_dump.size());
        }
        auto& stats = passes[cb_addr * 31 + db_addr];
        if (stats.draws++ == 0) {
            stats.first_seen = sequence++;
            stats = {1, stats.first_seen, cb_w, cb_h, db_w, db_h, cbs};
        }
        if (const auto now = std::chrono::steady_clock::now(); now - window >= std::chrono::seconds{4}) {
            const u64 frames = std::max<u64>(1, DebugState.GetFrameNum() - frames_at_start);
            std::vector<std::pair<u64, PassStats>> list(passes.begin(), passes.end());
            std::ranges::sort(list, std::greater{}, [](const auto& e) { return e.second.draws; });
            u64 total = 0;
            for (const auto& [k, p] : list) {
                total += p.draws;
            }
            std::string text;
            for (size_t i = 0; i < std::min<size_t>(list.size(), 20); ++i) {
                const auto& p = list[i].second;
                text += fmt::format("\n  {:5.0f} draws/frame ({:4.1f}%): {} color {}x{}, depth {}x{}",
                                    double(p.draws) / frames, 100.0 * p.draws / total, p.cbs, p.cb_w,
                                    p.cb_h, p.db_w, p.db_h);
            }
            LOG_WARNING(Render_Vulkan, "DIAG-116: {:.0f} draws/frame over {} frames in {} passes:{}",
                        double(total) / frames, frames, list.size(), text);
            passes.clear();
            window = now;
            frames_at_start = DebugState.GetFrameNum();
        }
    }
}

void Rasterizer::EliminateFastClear() {
    auto& col_buf = liverpool->DrawRegs().color_buffers[0];
    if (!col_buf || !col_buf.info.fast_clear) {
        return;
    }
    VideoCore::TextureCache::ImageDesc desc(col_buf, liverpool->DrawCbExtent(0));
    const auto image_id = texture_cache.FindImage(desc);
    const auto& image_view = texture_cache.FindRenderTarget(image_id, desc);
    if (!texture_cache.IsMetaCleared(col_buf.CmaskAddress(), col_buf.view.slice_start)) {
        return;
    }
    for (u32 slice = col_buf.view.slice_start; slice <= col_buf.view.slice_max; ++slice) {
        texture_cache.TouchMeta(col_buf.CmaskAddress(), slice, false);
    }
    auto& image = texture_cache.GetImage(image_id);
    const auto clear_value = LiverpoolToVK::ColorBufferClearValue(col_buf);

    ScopeMarkerBegin(fmt::format("EliminateFastClear:MRT={:#x}:M={:#x}", col_buf.Address(),
                                 col_buf.CmaskAddress()));
    runtime.ClearImage(&image, desc.view_info.range, clear_value);
    ScopeMarkerEnd();
}

} // namespace Vulkan
