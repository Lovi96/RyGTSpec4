// REFACTOR-SGT-308: Rasterizer's draws, dispatches, flushes and submission, moved from vk_rasterizer.cpp.
#include "common/recorder_mutex.h"
#include "video_core/renderer_vulkan/vk_rasterizer_internal.h"

namespace Vulkan {


static std::pair<u32, u32> GetDrawOffsets(const AmdGpu::Regs& regs, const Shader::Info& info,
                                          const Shader::Gcn::FetchShaderData& fetch_shader) {
    u32 vertex_offset = regs.index_offset;
    u32 instance_offset = 0;
    if (!fetch_shader.Empty()) {
        if (vertex_offset == 0 && fetch_shader.vertex_offset_sgpr != -1) {
            vertex_offset = info.user_data[fetch_shader.vertex_offset_sgpr];
        }
        if (fetch_shader.instance_offset_sgpr != -1) {
            instance_offset = info.user_data[fetch_shader.instance_offset_sgpr];
        }
    }
    return {vertex_offset, instance_offset};
}
namespace {


bool DrawSetEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("SHADGT_LOG_DRAW_SET");
        return env && (env[0] == '1' || env[0] == '2');
    }();
    return enabled;
}

void NoteDrawSet(const std::array<const Shader::Info*, MaxShaderStages>& infos, int outcome) {
    const auto hash = [&](Shader::SwStage stage) {
        const auto* info = infos[static_cast<u32>(stage)];
        return info ? info->pgm_hash : 0;
    };
    NoteDrawKey(std::make_pair(hash(Shader::SwStage::Vertex), hash(Shader::SwStage::Fragment)),
                outcome);
}

// Dispatches are listed with 0xc0c0c0c0 as the vertex shader and the compute shader second.
void NoteDispatch(const ComputePipeline* pipeline, int outcome) {
    const u64 cs = pipeline ? pipeline->GetStage(Shader::SwStage::Compute).pgm_hash : 0;
    NoteDrawKey(std::make_pair(u64{0xc0c0c0c0}, cs), outcome);
}
} // namespace


bool Rasterizer::TemporalOwnsDisplay() {
#ifdef RYTY_GPU
    const auto id = ctx->cb_descs[0].image_id;
    return id && temporalDlss.HasDisplay(g_prepared_frames.load(std::memory_order_relaxed),
                                        texture_cache.GetImage(id).image_uid);
#else
    return false;
#endif
}
#ifdef RYTY_GPU
void Rasterizer::applyTemporalDlss(const GraphicsPipeline* pipeline, const RenderState& state,
                                 GtsSceneBinding* scene_binding) {
    if (!RytyGtsInRace() || Scheduler::ThreadRing() || ctx->dlssNativeDraw) return;
    const u64 frame = g_prepared_frames.load(std::memory_order_relaxed);
    const auto& regs = liverpool->DrawRegs();
    if (regs.num_indices > 6 || regs.num_instances.NumInstances() != 1) return;
    const auto* fragmentStage = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
    if (!fragmentStage || state.num_color_attachments == 0) return;
    const auto& fragment = *fragmentStage;
    const auto parameterAddress = [&](u64 size) -> VAddr {
        for (const auto& buffer : fragment.buffers) {
            if (buffer.IsSpecial() || buffer.is_written) continue;
            const auto sharp = buffer.GetSharp(fragment);
            if (sharp.base_address && sharp.GetSize() == size && IsMappedStart(sharp.base_address)) {
                return sharp.base_address;
            }
        }
        return 0;
    };
    const auto imageAt = [&](u32 index) -> VideoCore::Image* {
        const auto id = ctx->cb_descs[index].image_id;
        return id ? &texture_cache.GetImage(id) : nullptr;
    };
    auto* target = imageAt(0);
    if (!target) return;
    const auto size = vk::Extent2D{target->info.size.width, target->info.size.height};
    if (state.num_color_attachments == 2 && ctx->bound_textures.size() == 4 &&
        target->info.pixel_format == vk::Format::eR16G16B16A16Sfloat) {
        if (scene_binding) return;
        auto* resolved = imageAt(1);
        if (!resolved || resolved->info.pixel_format != vk::Format::eB10G11R11UfloatPack32 ||
            resolved->info.size.width != size.width || resolved->info.size.height != size.height) return;
        VideoCore::Image *color{}, *depth{}, *motion{}, *history{};
        for (const auto& binding : ctx->bound_textures) {
            auto& image = texture_cache.GetImage(binding.image_id);
            if (image.info.size.width != size.width || image.info.size.height != size.height ||
                image.info.num_samples != 1 || image.info.resources.layers != 1) return;
            if (image.info.props.is_depth || image.info.pixel_format == vk::Format::eR32Sfloat) depth = &image;
            else if (image.info.pixel_format == vk::Format::eR16G16Sfloat) motion = &image;
            else if (image.info.pixel_format == vk::Format::eB10G11R11UfloatPack32) color = &image;
            else if (image.info.pixel_format == vk::Format::eR16G16B16A16Sfloat) history = &image;
            else return;
        }
        if (!color || !depth || !motion || !history || color == resolved || history == target) return;
        std::array<float, 28> constants{};
        bool found = false;
        if (const VAddr address = parameterAddress(sizeof(constants))) {
            Common::CopyGuest(constants.data(), reinterpret_cast<const void*>(address),
                              sizeof(constants));
            if (!std::ranges::all_of(constants, [](float x) { return std::isfinite(x); })) return;
            if (std::abs(constants[14] - size.width*.5f) > .01f ||
                std::abs(constants[15] + size.height*.5f) > .01f ||
                constants[16] != size.width || constants[17] != size.height ||
                std::abs(constants[20]*constants[14]) > 1.f ||
                std::abs(constants[21]*constants[15]) > 1.f) return;
            found = true;
        }
        if (found) temporalDlss.Capture(frame, *color, *depth, *motion, *resolved, constants);
        return;
    }

    if (!scene_binding || size != temporalDlss.RenderSize() ||
        state.num_color_attachments != 1 || ctx->db_desc.first ||
        regs.blend_control[0].enable ||
        target->info.pixel_format != vk::Format::eA2B10G10R10UnormPack32 ||
        (!parameterAddress(304) && !parameterAddress(288))) return;
    const BoundTexture* scene{};
    for (const auto& binding : ctx->bound_textures) {
        if (!temporalDlss.HasScene(frame, texture_cache.GetImage(binding.image_id).image_uid)) continue;
        if (scene) return;
        scene = &binding;
    }
    if (scene) {
        temporalDlss.BindSceneColor(scene->desc->view_info, ctx->image_infos[scene->descriptor_index],
                                    *scene_binding);
    }
}
#endif



#ifdef RYTY_GPU
bool Rasterizer::JoinNext(u32 index_offset) { // PERF-GT7-837
    if (host_markers_enabled || !native->JoinNext(index_offset)) {
        return false;
    }
    if (auto& draws = Common::GetWorkCounters().draws; Common::RecorderMutex::On()) {
        draws.store(draws.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    } else {
        ++draws;
    }
    return true;
}
#endif

void Rasterizer::Draw(bool is_indexed, u32 index_offset, bool world_hud) {
    RENDERER_TRACE;
    if (auto& draws = Common::GetWorkCounters().draws; Common::RecorderMutex::On()) {
        // PERF-GT7-722: one thread draws at a time; a locked count would wait for the last draw's stores.
        draws.store(draws.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    } else {
        ++draws;
    }
#ifdef RYTY_GPU
    if (native) {
        Common::PhaseTimer native_total_timer{Common::Phase::DrawTotal};
        native->Draw(is_indexed, index_offset, nullptr, world_hud); // NAT-100
        return;
    }
#endif
    if (frame_dump_write_old) {
        FrameDumpWriteOld(); // NAT-116
    }
    // EXP-119 (SHADGT_CEIL_SKIPDRAW=1 after SHADGT_CEIL_AFTER seconds, measurement only, nothing
    // is drawn): the frame rate with draws costing nothing on the recorder.
    static const bool ceil_skip = [] {
        const char* env = std::getenv("SHADGT_CEIL_SKIPDRAW");
        return env && env[0] == '1';
    }();
    if (ceil_skip) {
        static const auto after = [] {
            const char* env = std::getenv("SHADGT_CEIL_AFTER");
            return std::chrono::steady_clock::now() + std::chrono::seconds(env ? std::atoi(env) : 0);
        }();
        if (std::chrono::steady_clock::now() >= after) {
            return;
        }
    }
    using Common::Phase;
    using Common::PhaseTimer;
    PhaseTimer total_timer{Phase::DrawTotal};

    {
        PhaseTimer t{Phase::DrawSetup};
        SubmitChunkIfNeeded();
        scheduler.PopPendingOperations();
    }
    // MT-002 test (SHADGT_MT_RING_TEST=1): the draw's commands go through a second ring and are
    // put back in order as a chunk, as a worker's will be.
    static const bool ring_test = [] {
        const char* env = std::getenv("SHADGT_MT_RING_TEST");
        return env && env[0] == '1';
    }();
    struct ChunkScope {
        Scheduler* scheduler{};
        CommandRing* worker{};
        u64 start{};
        ~ChunkScope() {
            if (worker) {
                Scheduler::SetThreadRing(nullptr);
                scheduler->RecordChunk(worker, start, worker->Recorded());
            }
        }
    } chunk_scope;
    if (ring_test && scheduler.HasCommandThread()) {
        static std::unique_ptr<CommandRing> test_ring = scheduler.NewWorkerRing();
        chunk_scope = {&scheduler, test_ring.get(), test_ring->Recorded()};
        Scheduler::SetThreadRing(test_ring.get());
    }

    const auto& regs = liverpool->DrawRegs();
    if (DrawSetEnabled()) {
        auto& shape = t_draw_shape;
        shape = {};
        shape.prim = u32(regs.primitive_type);
        shape.instances = regs.num_instances.NumInstances();
        shape.indices = regs.num_indices;
        for (u32 i = 0; i < AmdGpu::NUM_COLOR_BUFFERS; ++i) {
            if (regs.color_buffers[i]) {
                if (shape.targets == 0) {
                    shape.width = regs.color_buffers[i].Pitch();
                    shape.height = regs.color_buffers[i].Height();
                    shape.format = u32(regs.color_buffers[i].GetDataFmt());
                    shape.blend = regs.blend_control[i].enable;
                }
                ++shape.targets;
            }
        }
    }
    // EXP-128 (SHADGT_PASS_SKIP=<w>x<h>:<n>,...): draws into a color target of that size are
    // recorded only every n-th frame; the target keeps its last contents in between (a pass the
    // game redraws every frame, such as a reflection or mirror view, updated at a lower rate).
    static const auto pass_skips = [] {
        std::vector<std::array<u32, 3>> rules;
        if (const char* env = std::getenv("SHADGT_PASS_SKIP")) {
            std::string text = env;
            size_t at = 0;
            while (at < text.size()) {
                u32 w = 0, h = 0, n = 0;
                if (std::sscanf(text.c_str() + at, "%ux%u:%u", &w, &h, &n) == 3 && n > 1) {
                    rules.push_back({w, h, n});
                }
                const size_t comma = text.find(',', at);
                if (comma == std::string::npos) {
                    break;
                }
                at = comma + 1;
            }
        }
        return rules;
    }();
    if (!pass_skips.empty() && regs.color_buffers[0]) {
        const auto& cb = regs.color_buffers[0];
        for (const auto& [w, h, n] : pass_skips) {
            if (cb.Pitch() == w && cb.Height() == h && DebugState.GetFrameNum() % n != 0) {
                return;
            }
        }
    }
    const GraphicsPipeline* pipeline{};
    bool quad_triangles = false;
    u32 num_quad_indices = 0;
    {
        PhaseTimer t{Phase::Pipeline};
        if (!FilterDraw()) {
            return;
        }
        const bool quad_list = regs.primitive_type == AmdGpu::PrimitiveType::QuadList;
        quad_triangles = quad_list && Common::PerfFeatureEnabled(28) &&
                         CanDrawQuadListAsTriangles(is_indexed, index_offset);
        pipeline = AcquireGraphicsPipeline(
            {
                .vertex_sgpr_offset = 0,
                .instance_sgpr_offset = 0,
                .tessellate_quads = quad_list && !quad_triangles,
            },
            !quad_list);
        if (!pipeline || !pipeline->Handle()) {
            if (DrawSetEnabled()) NoteDrawSet(pipeline_cache.SelectedInfos(), 1);
            return;
        }
    }
    // DIAG-138 (SHADGT_SKIP_PS=<hex,hex,...>): draws with these pixel shaders are skipped, to
    // find which draws make an effect.
    static const std::vector<u64> skip_ps = [] {
        std::vector<u64> list;
        if (const char* env = std::getenv("SHADGT_SKIP_PS")) {
            std::string text{env};
            size_t position = 0;
            while (position < text.size()) {
                const size_t end = std::min(text.find(',', position), text.size());
                list.push_back(std::strtoull(text.substr(position, end - position).c_str(), nullptr, 16));
                position = end + 1;
            }
        }
        return list;
    }();
    {
        const auto& infos = pipeline_cache.SelectedInfos();
        const auto* vs = infos[static_cast<u32>(Shader::SwStage::Vertex)];
        const auto* ps = infos[static_cast<u32>(Shader::SwStage::Fragment)];
        if (ps) {
            NoteMenuBarDraw(vs ? vs->pgm_hash : 0, ps->pgm_hash); // FIX-127
        }
    }
    if (!skip_ps.empty()) {
        const auto* ps = pipeline_cache.SelectedInfos()[static_cast<u32>(Shader::SwStage::Fragment)];
        if (ps && std::ranges::find(skip_ps, ps->pgm_hash & 0xffffffff) != skip_ps.end()) {
            return;
        }
    }

    {
        PhaseTimer t{Phase::RenderTargets};
        PrepareRenderState(pipeline);
    }
    VideoCore::BufferCache::t_ceil_draw = true; // EXP-127
    struct CeilDrawEnd {
        ~CeilDrawEnd() {
            VideoCore::BufferCache::t_ceil_draw = false;
        }
    } ceil_draw_end;
    {
        PhaseTimer t{Phase::VertexIndex};
        BindVertexBuffers(pipeline);
        if (quad_triangles) {
            num_quad_indices = BindQuadListIndices(is_indexed, index_offset);
        } else if (is_indexed) {
            BindIndexBuffer(index_offset);
        }
    }
    if (!BindResources(pipeline)) {
        if (DrawSetEnabled()) NoteDrawSet(pipeline_cache.SelectedInfos(), 2);
        return;
    }
    // DIAG-113 (SHADGT_DIAG_REUSE=1): how many draws bind exactly what a draw of the last
    // ~33 ms bound (pipeline, image views, non-stream buffers; stream offsets ignored), i.e. what
    // a draw-state cache could reuse.
    static const bool diag_reuse = [] {
        const char* env = Common::DiagEnv("SHADGT_DIAG_REUSE");
        return env && env[0] == '1';
    }();
    if (diag_reuse) {
        static std::unordered_set<u64> current, previous;
        static auto window = std::chrono::steady_clock::now();
        static auto report = window;
        static u64 draws = 0, hits = 0, stream_bindings = 0;
        const auto now = std::chrono::steady_clock::now();
        if (now - window >= std::chrono::milliseconds(33)) {
            previous.swap(current);
            current.clear();
            window = now;
        }
        u64 h = XXH3_64bits(&pipeline, sizeof(pipeline));
        for (const auto& info : ctx->image_infos) {
            h = XXH3_64bits_withSeed(&info.imageView, sizeof(info.imageView), h);
        }
        const vk::Buffer stream = buffer_cache.GetStreamBuffer().Handle();
        for (const auto& info : ctx->buffer_infos) {
            if (info.buffer == stream) {
                ++stream_bindings;
                continue;
            }
            h = XXH3_64bits_withSeed(&info, sizeof(info), h);
        }
        ++draws;
        hits += previous.contains(h) || current.contains(h);
        current.insert(h);
        if (now - report >= std::chrono::seconds(2)) {
            LOG_WARNING(Render_Vulkan,
                        "DIAG-113: {} draws, {} bind what a draw of the last ~33 ms bound "
                        "({:.0f}%), {:.1f} stream bindings per draw",
                        draws, hits, draws ? 100.0 * hits / draws : 0.0,
                        draws ? double(stream_bindings) / draws : 0.0);
            draws = hits = stream_bindings = 0;
            report = now;
        }
    }
    if (DrawSetEnabled()) {
        const auto& stages = pipeline->GetStages();
        const auto* vs = stages[u32(Shader::SwStage::Vertex)];
        const auto* fs = stages[u32(Shader::SwStage::Fragment)];
        NoteDrawKey(std::make_pair(vs ? vs->pgm_hash : 0, fs ? fs->pgm_hash : 0), 0);
    }
    RenderState state;
#ifdef RYTY_GPU
    GtsSceneBinding scene_binding;
#endif
    {
        PhaseTimer t{Phase::BeginRendering};
        // UI-HIRES: draws into a display buffer after the scene composite go to its proxy.
        const auto ui_hires =
            UiHires::Prepare(*ctx, std::bit_width(pipeline->GetGraphicsKey().mrt_mask),
                             pipeline->GetGraphicsKey().color_buffers[0].hdr_ui_layer, instance,
                             scheduler, runtime, texture_cache, TemporalOwnsDisplay());
        if (ui_hires.skip) {
            return; // HDR-UI: a UI-layer pipeline with no UI layer to draw into
        }
        state = BeginRendering(pipeline);
        FinalizeTextureLayouts(&state);
        if (frame_dump_collecting) {
            FrameDumpNoteOld(); // NAT-116
        }
        if (FrameDumpActive() || ExposureLogOn()) {
            FrameDumpPass(regs, state, pipeline); // NAT-117
        }
#ifdef RYTY_GPU
        if (!ui_hires.proxy && temporalDlss.Enabled()) {
            applyTemporalDlss(pipeline, state, &scene_binding);
        }
        prepareNativeHud(state);
#endif

        if (ctx->needs_barrier) {
            runtime.FlushBarriers();
        }
        UiHires::Apply(ui_hires, *ctx, state, instance);
    }

    const auto& vs_info = pipeline->GetStage(Shader::SwStage::Vertex);
    const auto& fetch_shader = pipeline->GetFetchShader();
    const auto [vertex_offset, instance_offset] = GetDrawOffsets(regs, vs_info, fetch_shader);

    const auto record_draw = [&] {
        {
            PhaseTimer t{Phase::Descriptors};
            pipeline->BindResources(ctx->set_writes, ctx->set_write_sets, ctx->push_data);
        }
        {
            PhaseTimer t{Phase::DynamicState};
            UpdateDynamicState(pipeline, is_indexed, quad_triangles);
            scheduler.BeginRendering(state);
        }
        PhaseTimer record_timer{Phase::Record};

        const auto cmdbuf = scheduler.CommandBuffer();
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline->Handle());
        if (pipeline->SampleLocationSamples() != 0) {
            DynState().ResendSampleLocations(cmdbuf); // NEO-GTS-508
        }

        if (quad_triangles) {
            // Non-indexed quads index from 0 with the first vertex as the vertex offset, which
            // gives the vertex shader the same vertex indices as the original draw.
            if (num_quad_indices != 0) {
                cmdbuf.drawIndexed(num_quad_indices, regs.num_instances.NumInstances(), 0,
                                   s32(vertex_offset), instance_offset);
            }
        } else if (is_indexed) {
            cmdbuf.drawIndexed(regs.num_indices, regs.num_instances.NumInstances(), 0,
                               s32(vertex_offset), instance_offset);
        } else {
            cmdbuf.draw(regs.num_indices, regs.num_instances.NumInstances(), vertex_offset,
                        instance_offset);
        }
    };
    record_draw();
    DebugState.IncDrawCall();
#ifdef RYTY_GPU
    if (scene_binding.slot) {
        scene_binding.Restore();
        auto& display = texture_cache.GetImage(ctx->cb_descs[0].image_id);
        const auto frame = g_prepared_frames.load(std::memory_order_relaxed);
        temporalDlss.Resolve(frame, display);
        if (!temporalDlss.HasDisplay(frame, display.image_uid)) {
            // The resolve sampled this target. Restore its attachment layout before drawing again.
            state = BeginRendering(pipeline);
            FinalizeTextureLayouts(&state);
            runtime.FlushBarriers();
            record_draw();
        }
    } else if (temporalDlss.Enabled()) {
        applyTemporalDlss(pipeline, state);
    }
#endif

#ifndef NDEBUG
    // DIAG-041: draws into GT Sport's car thumbnail (448x126 linear targets) and into the watched
    // images of its chain: the shaders, every image and buffer they touch, and empty bindings.
    // DIAG-043: kept in memory and written out (with image dumps) when the thumbnail is drawn.
    bool dump_thumbnail_chain = false;
    RecordDiagHistory(pipeline, false, regs.num_indices);
    // DIAG-104 (with SHADGT_DIAG_HISTORY=1): while user\log\trace-frame exists, the next whole
    // frame drawn into a display buffer is traced: every draw it came from, how each picture got
    // its contents, and the pictures dumped to user\log (dep frame_*.bin). For GT Sport's pink
    // effect rectangles.
    if (DiagHistoryEnabled()) {
        // Also on its own: every 10th frame, 4 points of the finished frame are read, and a frame
        // with the pink rectangles (magenta where they always appear) is traced, at most once
        // per 15 s and 6 times per run. Traces are numbered (frame1, frame2, ...).
        static auto last_check = std::chrono::steady_clock::time_point{};
        static auto last_trace = std::chrono::steady_clock::time_point{};
        static bool asked = false;
        static u32 traces = 0;
        static u32 frames = 0;
        static VideoCore::ImageId pending{};
        const auto now = std::chrono::steady_clock::now();
        const auto trigger = Common::FS::GetUserPath(Common::FS::PathType::LogDir) / "trace-frame";
        if (!asked && now - last_check > std::chrono::milliseconds{500}) {
            last_check = now;
            std::error_code ec;
            asked = std::filesystem::exists(trigger, ec);
        }
        const auto rt = ctx->cb_descs[0].image_id;
        if (rt) {
            const auto& info = texture_cache.GetImage(rt).info;
            const bool display = info.pixel_format == vk::Format::eA2B10G10R10UnormPack32 &&
                                 info.size.width >= 1280;
            if (display && pending && pending != rt) {
                bool pink = false;
                if (!asked && traces < 6 && ++frames % 10 == 0 &&
                    now - last_trace > std::chrono::seconds{15}) {
                    const auto& pinfo = texture_cache.GetImage(pending).info;
                    const u32 w = pinfo.size.width;
                    const u32 h = pinfo.size.height;
                    const std::array<std::pair<u32, u32>, 4> points{{{w / 10, h * 93 / 100},
                                                                     {w / 2, h * 93 / 100},
                                                                     {w * 9 / 10, h * 93 / 100},
                                                                     {w * 9 / 10, h * 70 / 100}}};
                    std::array<u32, 4> texels{};
                    u32 magenta = 0;
                    if (texture_cache.ReadTexels32(pending, points, texels)) {
                        for (const u32 t : texels) {
                            const u32 c0 = t & 1023;
                            const u32 c1 = (t >> 10) & 1023;
                            const u32 c2 = (t >> 20) & 1023;
                            magenta += c0 > 800 && c2 > 800 && c1 < 300;
                        }
                    }
                    pink = magenta >= 2;
                }
                if (asked || pink) {
                    ++traces;
                    last_trace = now;
                    diag_trace_tag = fmt::format("frame{}", traces);
                    LOG_WARNING(Render_Vulkan, "DIAG-104: tracing frame ({})",
                                pink ? "pink seen" : "asked");
                    TraceImageDependencies(pending);
                    std::error_code ec;
                    std::filesystem::remove(trigger, ec);
                    asked = false;
                    pending = {};
                } else {
                    pending = rt;
                }
            } else if (display) {
                pending = rt;
            }
        }
    }
    // DIAG-045: GT Sport accumulates the thumbnail's car frames into a 1600x900 target; trace the
    // frame being added while the images it was made from are still alive.
    {
        const auto rt = ctx->cb_descs[0].image_id;
        const auto& stages = pipeline->GetStages();
        const auto* fs = stages[u32(Shader::SwStage::Fragment)];
        if (rt && fs && fs->pgm_hash == 0x5589ec47) {
            const auto& info = texture_cache.GetImage(rt).info;
            static u32 accumulation_traces = 0;
            if (info.size.width == 1600 && info.size.height == 900 && accumulation_traces < 2) {
                for (const auto image_id : ctx->bound_images) {
                    if (!texture_cache.GetImage(image_id).binding.is_target) {
                        ++accumulation_traces;
                        diag_trace_source = image_id;
                        diag_trace_tag = fmt::format("acc{}", accumulation_traces);
                        break;
                    }
                }
            }
        }
    }
    {
        bool thumbnail = false;
        bool watched = false;
        for (u32 cb = 0; cb < std::bit_width(pipeline->GetGraphicsKey().mrt_mask); ++cb) {
            const auto image_id = ctx->cb_descs[cb].image_id;
            if (image_id) {
                const auto& info = texture_cache.GetImage(image_id).info;
                thumbnail |=
                    info.size.width == 448 && info.size.height == 126 && !info.props.is_tiled;
                watched |= VideoCore::IsWatchedImageAddress(info.guest_address, info.guest_size);
            }
        }
        if (thumbnail || watched) {
            static u64 records = 0;
            std::string images;
            for (const auto image_id : ctx->bound_images) {
                const auto& image = texture_cache.GetImage(image_id);
                images += fmt::format(
                    " | img {} {:#x} {}x{} {} {} gpu={} ver={}", image_id.index,
                    image.info.guest_address, image.info.size.width, image.info.size.height,
                    vk::to_string(image.info.pixel_format), AmdGpu::NameOf(image.info.tile_mode),
                    True(image.flags & VideoCore::ImageFlagBits::GpuModified),
                    image.contents_version);
            }
            for (u32 cb = 0; cb < std::bit_width(pipeline->GetGraphicsKey().mrt_mask); ++cb) {
                if (const auto image_id = ctx->cb_descs[cb].image_id) {
                    const auto& image = texture_cache.GetImage(image_id);
                    images += fmt::format(
                        " | rt{} {} {:#x} {}x{} {} mask {:#x}", cb, image_id.index,
                        image.info.guest_address, image.info.size.width, image.info.size.height,
                        vk::to_string(image.info.pixel_format), regs.color_target_mask.GetMask(cb));
                }
            }
            for (const auto& bound : ctx->bound_buffers) {
                if (bound.guest_address != 0) {
                    images += fmt::format(" | buf {:#x}+{:#x}{}", bound.guest_address, bound.size,
                                          bound.is_written ? " w" : "");
                }
            }
            images += ctx->diag_empty_bindings;
            images += fmt::format(" | {} {}", is_indexed ? "indexed" : "draw", regs.num_indices);
            const auto hash = [&](Shader::SwStage stage) -> u64 {
                const auto* info = pipeline->GetStages()[u32(stage)];
                return info ? info->pgm_hash : 0;
            };
            VideoCore::PushDiagRecord(fmt::format(
                "DIAG-041: {} draw {} vs {:#x} fs {:#x}{}", thumbnail ? "thumbnail" : "watched",
                ++records, hash(Shader::SwStage::Vertex), hash(Shader::SwStage::Fragment), images));
            if (thumbnail) {
                VideoCore::FlushDiagRecords(400);
                // DIAG-043: once per thumbnail source picture, the pictures of the whole chain.
                static u64 dumped_version = ~0ULL;
                for (const auto image_id : ctx->bound_images) {
                    const auto& image = texture_cache.GetImage(image_id);
                    if (!image.binding.is_target && image.contents_version != dumped_version) {
                        dumped_version = image.contents_version;
                        dump_thumbnail_chain = true;
                        diag_trace_source = image_id;
                        break;
                    }
                }
            }
        }
    }

#endif

    ResetBindings(false);
#ifndef NDEBUG

    if (diag_trace_source && !dump_thumbnail_chain) {
        TraceImageDependencies(diag_trace_source);
        diag_trace_source = {};
    }
    if (dump_thumbnail_chain) {
        diag_trace_tag = "thumb";
        static u32 dumps = 0;
        if (dumps < 3) {
            ++dumps;
            const auto dir = Common::FS::GetUserPath(Common::FS::PathType::LogDir);
            std::vector<VideoCore::ImageId> seen;
            for (const VAddr base : VideoCore::WatchedImageWindows()) {
                texture_cache.ForEachImageInRegion(base, VideoCore::WatchedImageWindowSize,
                                                   [&](VideoCore::ImageId id, VideoCore::Image&) {
                                                       if (std::ranges::find(seen, id) ==
                                                           seen.end()) {
                                                           seen.push_back(id);
                                                       }
                                                   });
            }
            u32 index = 0;
            for (const auto id : seen) {
                const auto& image = texture_cache.GetImage(id);
                const auto path = dir / fmt::format("chain{}_{:02}_{:#x}_{}x{}_{}_ver{}.bin", dumps,
                                                    index++, image.info.guest_address,
                                                    image.info.size.width, image.info.size.height,
                                                    vk::to_string(image.info.pixel_format),
                                                    image.contents_version);
                texture_cache.DumpImage(id, path);
            }
            LOG_WARNING(Render_Vulkan, "DIAG-043: dumped {} images of the thumbnail chain to {}",
                        index, dir.string());
        }
        if (diag_trace_source) {
            TraceImageDependencies(diag_trace_source);
            diag_trace_source = {};
        }
    }
#endif
}

void Rasterizer::DrawIndirect(bool is_indexed, VAddr arg_address, u32 offset, u32 stride,
                              u32 max_count, VAddr count_address, u16 vertex_sgpr_offset,
                              u16 instance_sgpr_offset) {
    RENDERER_TRACE;
    ++Common::GetWorkCounters().draws;
#ifdef RYTY_GPU
    if (native) {
        // NAT-161: GT Sport has no indirect draws; GT7 draws its GPU-driven vegetation and
        // ground cover (and their depth prepass and shadow passes) with DRAW_INDEX_INDIRECT,
        // with arguments compute shaders write just before.
        const NativeRenderer::IndirectDraw indirect{
            .address = arg_address + offset,
            .stride = stride,
            .max_count = max_count,
            .count_address = count_address,
            .vertex_sgpr_offset = vertex_sgpr_offset,
            .instance_sgpr_offset = instance_sgpr_offset,
        };
        native->Draw(is_indexed, 0, &indirect);
        return;
    }
#endif

    SubmitChunkIfNeeded();
    scheduler.PopPendingOperations();

    if (!FilterDraw()) {
        return;
    }

    const DrawIndirectParams params = {
        .vertex_sgpr_offset = vertex_sgpr_offset,
        .instance_sgpr_offset = instance_sgpr_offset,
        // PERF-028: the vertex count is in GPU memory, so quads cannot be expanded here.
        .tessellate_quads = true,
        .is_indirect = true,
    };
    const GraphicsPipeline* pipeline = AcquireGraphicsPipeline(params, false);
    if (!pipeline || !pipeline->Handle()) {
        if (DrawSetEnabled()) NoteDrawSet(pipeline_cache.SelectedInfos(), 1);
        return;
    }
    if (DrawSetEnabled()) NoteDrawSet(pipeline_cache.SelectedInfos(), 3);

    PrepareRenderState(pipeline);
    BindVertexBuffers(pipeline);
    if (is_indexed) {
        BindIndexBuffer();
    }

    const auto [buffer, base] =
        buffer_cache.ObtainBuffer(arg_address + offset, stride * max_count, false);
    ctx->needs_barrier |= runtime.IsBufferAccessed(buffer, base, stride * max_count);
    ctx->bound_buffers.emplace_back(buffer, base, stride * max_count, false); // FIX-016

    const VideoCore::Buffer* count_buffer;
    u64 count_offset;
    if (count_address != 0) {
        std::tie(count_buffer, count_offset) = buffer_cache.ObtainBuffer(count_address, 4, false);
        ctx->needs_barrier |= runtime.IsBufferAccessed(count_buffer, count_offset, 4);
        ctx->bound_buffers.emplace_back(count_buffer, count_offset, 4, false); // FIX-016
    }

    if (!BindResources(pipeline)) {
        return;
    }
    const auto ui_hires =
        UiHires::Prepare(*ctx, std::bit_width(pipeline->GetGraphicsKey().mrt_mask),
                         pipeline->GetGraphicsKey().color_buffers[0].hdr_ui_layer, instance,
                         scheduler, runtime, texture_cache, TemporalOwnsDisplay());
    if (ui_hires.skip) {
        return; // HDR-UI: a UI-layer pipeline with no UI layer to draw into
    }
    auto state = BeginRendering(pipeline);
    FinalizeTextureLayouts(&state);
#ifdef RYTY_GPU
    prepareNativeHud(state);
#endif

    if (ctx->needs_barrier) {
        runtime.FlushBarriers();
    }
    UiHires::Apply(ui_hires, *ctx, state, instance);

    pipeline->BindResources(ctx->set_writes, ctx->set_write_sets, ctx->push_data);
    UpdateDynamicState(pipeline, is_indexed);
    scheduler.BeginRendering(state);

    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline->Handle());
    if (pipeline->SampleLocationSamples() != 0) {
        DynState().ResendSampleLocations(cmdbuf); // NEO-GTS-508
    }

    if (is_indexed) {
        ASSERT(sizeof(VkDrawIndexedIndirectCommand) == stride);

        if (count_address != 0) {
            cmdbuf.drawIndexedIndirectCount(buffer->Handle(), base, count_buffer->Handle(),
                                            count_offset, max_count, stride);
        } else {
            cmdbuf.drawIndexedIndirect(buffer->Handle(), base, max_count, stride);
        }
        DebugState.IncDrawCall();
    } else {
        ASSERT(sizeof(VkDrawIndirectCommand) == stride);

        if (count_address != 0) {
            cmdbuf.drawIndirectCount(buffer->Handle(), base, count_buffer->Handle(), count_offset,
                                     max_count, stride);
        } else {
            cmdbuf.drawIndirect(buffer->Handle(), base, max_count, stride);
        }
        DebugState.IncDrawCall();
    }
    RecordDiagHistory(pipeline, false, max_count);

    ResetBindings(false);
}

void Rasterizer::DispatchDirect() {
    RENDERER_TRACE;
    ++Common::GetWorkCounters().dispatches;
#ifdef RYTY_GPU
    if (native) {
        Common::PhaseTimer native_total_timer{Common::Phase::DispatchTotal};
        native->DispatchDirect(); // NAT-100
        return;
    }
#endif
    Common::PhaseTimer total_timer{Common::Phase::DispatchTotal};

    SubmitChunkIfNeeded();
    scheduler.PopPendingOperations();

    const auto& cs_program = liverpool->DrawCsRegs();
    // PERF-055: selected on the command thread when it decoded the dispatch.
    const ComputePipeline* pipeline = AcquireComputePipeline();
    if (!pipeline) {
        if (DrawSetEnabled()) NoteDispatch(nullptr, 1);
        return;
    }

    const auto& cs = pipeline->GetStage(Shader::SwStage::Compute);
    if (ExecuteShaderHLE(cs, liverpool->DrawRegs(), cs_program, *this)) {
        if (DrawSetEnabled()) NoteDispatch(pipeline, 3);
        return;
    }

    if (!BindResources(pipeline)) {
        if (DrawSetEnabled()) NoteDispatch(pipeline, 2);
        return;
    }
    UiHires::BeforeDispatch(*ctx, scheduler, runtime, texture_cache);
    if (DrawSetEnabled()) NoteDispatch(pipeline, 0);
    if (FrameDumpActive()) {
        FrameDumpDispatch(cs, cs_program, false); // NAT-118
    }

    if (ctx->needs_barrier) {
        runtime.FlushBarriers();
    }

    scheduler.EndRendering();
    pipeline->BindResources(ctx->set_writes, ctx->set_write_sets, ctx->push_data);

    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline->Handle());
    cmdbuf.dispatch(cs_program.dim_x, cs_program.dim_y, cs_program.dim_z);
    DebugState.IncDispatch();
    RecordDiagHistory(pipeline, true, cs_program.dim_x * cs_program.dim_y * cs_program.dim_z);

    ResetBindings(true);
}

void Rasterizer::DispatchIndirect(VAddr address, u32 offset, u32 size) {
    RENDERER_TRACE;
    ++Common::GetWorkCounters().dispatches;
#ifdef RYTY_GPU
    if (native) {
        Common::PhaseTimer native_total_timer{Common::Phase::DispatchTotal};
        native->DispatchIndirect(address, offset, size); // NAT-100
        return;
    }
#endif

    SubmitChunkIfNeeded();
    scheduler.PopPendingOperations();

    const auto& cs_program = liverpool->DrawCsRegs();
    // PERF-055: looked up here (no selection for indirect dispatches), with fresh stage copies.
    const ComputePipeline* pipeline = AcquireComputePipeline();
    if (!pipeline) {
        return;
    }
    if (FrameDumpActive()) {
        FrameDumpDispatch(pipeline->GetStage(Shader::SwStage::Compute), cs_program,
                          true); // NAT-118
    }

    const auto [buffer, base] = buffer_cache.ObtainBuffer(address + offset, size, false);
    ctx->needs_barrier |= runtime.IsBufferAccessed(buffer, base, size);
    ctx->bound_buffers.emplace_back(buffer, base, size, false); // FIX-016

    if (!BindResources(pipeline)) {
        return;
    }
    UiHires::BeforeDispatch(*ctx, scheduler, runtime, texture_cache);

    if (ctx->needs_barrier) {
        runtime.FlushBarriers();
    }

    scheduler.EndRendering();
    pipeline->BindResources(ctx->set_writes, ctx->set_write_sets, ctx->push_data);

    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline->Handle());
    cmdbuf.dispatchIndirect(buffer->Handle(), base);
    DebugState.IncDispatch();
    RecordDiagHistory(pipeline, true, 0);

    ResetBindings(true);
}

u64 Rasterizer::Flush() {
    const u64 current_tick = scheduler.CurrentTick();
    SubmitInfo info{};
    scheduler.Flush(info);
    return current_tick;
}

void Rasterizer::Finish() {
    scheduler.Finish();
}

static void RecheckTonemapConstants() {
    for (auto& check : g_tonemap_checks) {
        if (check.checks_left == 0) {
            continue;
        }
        --check.checks_left;
        const auto* now = reinterpret_cast<const u32*>(check.address);
        u32 changed{};
        for (u32 i = 0; i < check.used.size(); ++i) {
            changed += now[i] != check.used[i];
        }
        LOG_WARNING(Render_Vulkan,
                    "Tonemap constants recheck {} at {:#x} (pass {}): {} dwords changed; "
                    "used [4..7]={:08x} {:08x} {:08x} {:08x} [47]={:08x}, now [4..7]={:08x} "
                    "{:08x} {:08x} {:08x} [47]={:08x}",
                    check.id, check.address, 2 - check.checks_left, changed, check.used[4],
                    check.used[5], check.used[6], check.used[7], check.used[47], now[4], now[5],
                    now[6], now[7], now[47]);
    }
    std::erase_if(g_tonemap_checks, [](const auto& check) { return check.checks_left == 0; });
}

void Rasterizer::WhenGpuDone(Common::UniqueFunction<void>&& func) {
    scheduler.DeferPriorityOperation(std::move(func));
}

void Rasterizer::OnSubmit() {
    RecheckTonemapConstants();
    texture_cache.ReleaseFinishedReadbacks();
    buffer_cache.ReleaseFinishedAsyncReadbacks();
    // GDS readbacks not taken by a deferred fence complete once this submission executes.
    if (auto async_readbacks = buffer_cache.TakePendingAsyncReadbacks(); !async_readbacks.empty()) {
        scheduler.DeferPriorityOperation([this, async_readbacks = std::move(async_readbacks)] {
            buffer_cache.CompleteAsyncReadbacks(async_readbacks);
        });
    }
    buffer_cache.TickFrame();
    ProcessDownloadsTimed(DrainSource::Submit);
    texture_cache.RunGarbageCollector();
    pipeline_cache.TrimUnusedPipelines();
    runtime.TickFrame();
}

void Rasterizer::OnFence(DrainSource source) {
    ProcessDownloadsTimed(source);
}

void Rasterizer::FinishForGds() {
#ifndef NDEBUG
    const auto start = std::chrono::steady_clock::now();
#endif
    scheduler.Finish();
#ifndef NDEBUG
    RecordDrain(DrainSource::GdsStore, start);
#endif
}

void Rasterizer::ProcessDownloadsTimed(DrainSource source) {
    if (!texture_cache.HasPendingReadbacks()) {
        texture_cache.ProcessDownloadImages();
        return;
    }
#ifndef NDEBUG
    const auto start = std::chrono::steady_clock::now();
#endif
    texture_cache.ProcessDownloadImages();
#ifndef NDEBUG
    RecordDrain(source, start);
#endif
}

void Rasterizer::RecordDrain(DrainSource source, std::chrono::steady_clock::time_point start) {
#ifndef NDEBUG
    // DIAG-016: synchronous GPU drains per source, reported every 2 seconds.
    const auto now = std::chrono::steady_clock::now();
    auto& stats = drain_stats;
    if (stats.window_start == std::chrono::steady_clock::time_point{}) {
        stats.window_start = now;
    }
    const u32 index = static_cast<u32>(source);
    ++stats.count[index];
    stats.total_us[index] +=
        std::chrono::duration_cast<std::chrono::microseconds>(now - start).count();
    if (now - stats.window_start < std::chrono::seconds{2}) {
        return;
    }
    static constexpr std::array names = {"submit",    "gfx_eos",         "gfx_eop",  "gfx_write",
                                         "asc_write", "asc_release_mem", "gds_store"};
    std::string summary;
    for (u32 i = 0; i < names.size(); ++i) {
        if (stats.count[i] != 0) {
            summary += fmt::format(" {}={}/{:.1f}ms", names[i], stats.count[i],
                                   stats.total_us[i] / 1000.0);
        }
    }
    LOG_WARNING(Render_Vulkan, "GPU drains in {:.1f} s (count/total):{}",
                std::chrono::duration<double>(now - stats.window_start).count(), summary);
    stats = {};
    stats.window_start = now;
#endif
}

} // namespace Vulkan
