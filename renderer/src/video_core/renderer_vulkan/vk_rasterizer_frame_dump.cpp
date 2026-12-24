// REFACTOR-SGT-308: Rasterizer's frame dumps, traces and deferred writes, moved from vk_rasterizer.cpp.
#include "video_core/renderer_vulkan/vk_rasterizer_internal.h"

namespace Vulkan {


void Rasterizer::FrameDumpNoteOld() {
    const auto note = [&](VideoCore::ImageId id) {
        if (id && std::ranges::find(frame_dump_old, id, &std::pair<VideoCore::ImageId, u64>::first) ==
                      frame_dump_old.end()) {
            frame_dump_old.emplace_back(id, texture_cache.GetImage(id).image_uid);
        }
    };
    for (const auto& binding : ctx->cb_descs) {
        note(binding.image_id);
    }
    note(ctx->db_desc.first);
}

bool Rasterizer::ExposureLogOn() {
    static const bool on = [] {
        const char* env = Common::DiagEnv("SHADGT_EXPOSURE_LOG");
        return env && env[0] == '1';
    }();
    return on;
}

void Rasterizer::ExposureLogShader(const Shader::Info& stage, const char* renderer) {
    // GT Sport's car shader 0x9030e833 gets the view's exposure in flattened dwords 108..111
    // (and 1/exposure in 111); dword 121.. tells the views apart.
    if (stage.pgm_hash != 0x9030e833 || stage.flattened_ud_buf.size() < 125) {
        return;
    }
    const std::array<u32, 2> now{stage.flattened_ud_buf[108], stage.flattened_ud_buf[122]};
    std::scoped_lock lock{exposure_mutex};
    if (now == exposure_last) {
        return;
    }
    exposure_last = now;
    static const float dump_exposure = [] {
        const char* env = Common::DiagEnv("SHADGT_FRAME_DUMP_EXPOSURE");
        return env && *env ? float(std::atof(env)) : -1.0f;
    }();
    const float key = std::bit_cast<float>(now[1]);
    if (dump_exposure > 0 && key > 0.28f && key < 0.31f &&
        std::bit_cast<float>(now[0]) >= dump_exposure && !exposure_dump_requested) {
        exposure_dump_requested = true;
        LOG_WARNING(Render_Vulkan, "EXP-LOG {} flip {}: exposure {} passed {}: frame dump",
                    renderer, exposure_flip, std::bit_cast<float>(now[0]), dump_exposure);
    }
    LOG_WARNING(Render_Vulkan, "EXP-LOG {} flip {}: exposure {} (view key {})", renderer,
                exposure_flip, std::bit_cast<float>(now[0]), std::bit_cast<float>(now[1]));
}

void Rasterizer::StartFrameDumpNow() {
#ifndef NDEBUG
    // FIX-156 (diagnosis): the dump collects from here to the next flip.
    if (!frame_dump_collecting && !frame_dump_done) {
        frame_dump_collecting = true;
        frame_dump_old.clear();
        FrameDumpEvent("---- dump started here (watched fill) ----");
    }
#endif
}

void Rasterizer::FrameDumpFlip() {
#if !defined(NDEBUG) || defined(SHADGT_DIAGNOSTICS)
#ifdef NDEBUG
    if (!debug_frame_dump_active && !VideoCore::DebugFrameDumpRequested()) return;
#endif
    // FIX-158 (diagnosis, SHADGT_PEEK=<hex address>[,...], SHADGT_PEEK_AT=<seconds>): the first
    // eight floats guest memory holds at each address, at 240 flips from that time on (what the
    // CPU reads back of GPU results, per frame).
    static const std::vector<VAddr> peek = [] {
        std::vector<VAddr> list;
        const char* env = Common::DiagEnv("SHADGT_PEEK");
        for (const char* at = env; at && *at;) {
            char* end = nullptr;
            const VAddr address = std::strtoull(at, &end, 16);
            if (end == at) {
                break;
            }
            list.push_back(address);
            at = *end == ',' ? end + 1 : end;
        }
        return list;
    }();
    if (!peek.empty()) {
        static const double peek_at = [] {
            const char* env = Common::DiagEnv("SHADGT_PEEK_AT");
            return env ? std::atof(env) : 200.0;
        }();
        static const auto peek_start = std::chrono::steady_clock::now();
        static u32 peeked = 0;
        const double since =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - peek_start).count();
        if (since >= peek_at && peeked < 240) {
            ++peeked;
            for (const VAddr address : peek) {
                std::array<float, 8> v{};
                if (ReadGuestMemory(v.data(), address, sizeof(v))) {
                    LOG_WARNING(Render_Vulkan, "FIX-158 peek: flip {} {:#x}: {} {} {} {} {} {} {} {}",
                                peeked, address, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]);
                }
            }
        }
    }
    if (ExposureLogOn()) {
        // The brightness grids drawn four or more flips ago, as the CPU reads them now.
        std::scoped_lock lock{exposure_mutex};
        ++exposure_flip;
        for (auto it = exposure_targets.begin(); it != exposure_targets.end();) {
            if (exposure_flip - it->second < 4) {
                ++it;
                continue;
            }
            std::array<u16, 64 * 16 * 4> grid{};
            if (ReadGuestMemory(grid.data(), it->first, sizeof(grid))) {
                std::array<double, 3> sum{};
                u32 bad = 0;
                for (size_t i = 0; i < grid.size(); i += 4) {
                    for (u32 c = 0; c < 3; ++c) {
                        const u32 h = grid[i + c];
                        const u32 e = (h >> 10) & 0x1f;
                        const float m = float(h & 0x3ff);
                        const float v = e == 31 ? std::numeric_limits<float>::infinity()
                                        : e == 0 ? m * std::ldexp(1.0f, -24)
                                                 : (1.0f + m / 1024.0f) * std::ldexp(1.0f, int(e) - 15);
                        if (!std::isfinite(v)) {
                            ++bad;
                        } else {
                            sum[c] += v;
                        }
                    }
                }
                const double n = grid.size() / 4.0;
                LOG_WARNING(Render_Vulkan, "EXP-LOG flip {}: brightness {:#x} (drawn at flip {}) "
                            "mean {:.5f} {:.5f} {:.5f}, {} not finite",
                            exposure_flip, it->first, it->second, sum[0] / n, sum[1] / n,
                            sum[2] / n, bad);
            }
            it = exposure_targets.erase(it);
        }
    }
    // SHADGT_FRAME_DUMP_AT=<seconds>[,<seconds>...]: one dump at each time (FIX-156 diagnosis:
    // several frames of one run, e.g. a lit and a dark cockpit).
    static const std::vector<double> dump_times = [] {
        std::vector<double> times;
        if (const char* env = Common::DiagEnv("SHADGT_FRAME_DUMP_AT"); env && *env) {
            std::string list{env};
            for (size_t pos = 0; pos < list.size();) {
                const size_t end = std::min(list.find(',', pos), list.size());
                times.push_back(std::atof(list.substr(pos, end - pos).c_str()));
                pos = end + 1;
            }
        }
        return times;
    }();
    if (!debug_frame_dump_active && frame_dump_done && frame_dump_mem.empty() &&
        frame_dump_index + 1 < dump_times.size()) {
        ++frame_dump_index;
        frame_dump_done = false;
    }
    const double dump_at = frame_dump_index < dump_times.size() ? dump_times[frame_dump_index] : -1.0;
    static const auto start = std::chrono::steady_clock::now();
    // FIX-153 (diagnosis): ten flips after the dump, the guest memory of the frame's CPU
    // read-back targets as the CPU sees it.
    if (frame_dump_done && !frame_dump_mem.empty() && ++frame_dump_mem_wait >= 10) {
        std::string list;
        for (const VAddr address : frame_dump_mem) {
            std::vector<u8> bytes(16_KB);
            const bool read = ReadGuestMemory(bytes.data(), address, bytes.size());
            list += fmt::format("{:#x} {}\n", address, read ? "read" : "unreadable");
            if (read) {
                if (std::FILE* file = std::fopen(
                        (frame_dump_mem_dir / fmt::format("mem_{:x}.bin", address)).string().c_str(),
                        "wb")) {
                    std::fwrite(bytes.data(), 1, bytes.size(), file);
                    std::fclose(file);
                }
            }
        }
        if (std::FILE* file =
                std::fopen((frame_dump_mem_dir / "mem.txt").string().c_str(), "w")) {
            std::fwrite(list.data(), 1, list.size(), file);
            std::fclose(file);
        }
        frame_dump_mem.clear();
    }
    // DIAG-202: a frame-dump.now file next to GTSport.exe dumps the next frame into
    // user\log\dump-native-exp (or dump-old-exp), as SHADGT_FRAME_DUMP_AT does at a fixed time.
    // DIAG-172 (diagnosis): a dump.now file there dumps the next frame into
    // dump-<old|native>-now<n> instead. Both are removed when taken.
    static u32 now_dumps = 0;
    static bool now_request = false;
    {
        static auto last_check = std::chrono::steady_clock::now();
        const auto check_now = std::chrono::steady_clock::now();
        if (!debug_frame_dump_active && !frame_dump_collecting && !now_request &&
            frame_dump_mem.empty() && check_now - last_check > std::chrono::milliseconds(500)) {
            last_check = check_now;
            static const auto trigger_dir =
                Common::FS::GetUserPath(Common::FS::PathType::UserDir).parent_path();
            std::error_code trigger_error;
            if (std::filesystem::remove(trigger_dir / "frame-dump.now", trigger_error)) {
                LOG_WARNING(Render_Vulkan, "DIAG-202: frame-dump.now: dumping the next frame");
                exposure_dump_requested = true;
                frame_dump_done = false;
            } else if (std::filesystem::remove(trigger_dir / "dump.now", trigger_error)) {
                now_request = true;
                frame_dump_done = false;
                ++now_dumps;
            }
        }
    }
    if (debug_frame_dump_active && frame_dump_done && frame_dump_mem.empty() &&
        !frame_dump_write_old) {
        debug_frame_dump_active = false;
        frame_dump_done = debug_frame_dump_previous_done;
        VideoCore::FinishDebugFrameDump();
    }
    const double now = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    if (!debug_frame_dump_active && !frame_dump_collecting && frame_dump_mem.empty() &&
        !frame_dump_write_old && !now_request && (frame_dump_done || !exposure_dump_requested) &&
        (dump_at < 0 || now < dump_at || frame_dump_done) && VideoCore::BeginDebugFrameDump()) {
        const auto stamp = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        const auto parent = Common::FS::GetUserPath(Common::FS::PathType::LogDir);
        std::error_code ec;
        const auto space = std::filesystem::space(parent, ec);
        bool created = false;
        if (ec) {
            LOG_ERROR(Render_Vulkan, "F8 capture: cannot check free disk space: {}", ec.message());
        } else if (space.available < (2ull << 30)) {
            LOG_ERROR(Render_Vulkan, "F8 capture: at least 2 GiB of free disk space is required");
        } else {
            for (unsigned suffix = 0; suffix < 1000; ++suffix) {
                debug_frame_dump_dir = parent / fmt::format("dump-{}-{}-{}", VideoCore::FullFrameDump() ? "f1" : "f8", stamp, suffix);
                if ((created = std::filesystem::create_directory(debug_frame_dump_dir, ec))) {
                    break;
                }
                if (ec) {
                    break;
                }
            }
            if (!created) {
                LOG_ERROR(Render_Vulkan, "F8 capture: cannot create output directory: {}",
                          ec ? ec.message() : "all names are already in use");
            }
        }
        if (!created) {
            VideoCore::FinishDebugFrameDump();
        } else {
            debug_frame_dump_active = true;
            debug_frame_dump_previous_done = frame_dump_done;
            frame_dump_done = false;
            VideoCore::RequestScreenshotToPath(debug_frame_dump_dir / "screenshot.png");
            if (VideoCore::FullFrameDump()) {
                VideoCore::RequestScreenshotToPath(debug_frame_dump_dir / "visible.png",
                                                   VideoCore::ScreenshotRequest::WithOverlays);
            }
            LOG_WARNING(Render_Vulkan, "F8 capture: {} (screenshot at next present)",
                        debug_frame_dump_dir.string());
        }
    }
    if ((dump_at < 0 && !exposure_dump_requested && !now_request && !frame_dump_collecting &&
         !debug_frame_dump_active) ||
        frame_dump_done) {
        return;
    }
    // NAT-128 (SHADGT_FRAME_DUMP_FRAMES=n): n frames are collected (events of each, the targets and
    // textures as the last one left them), for work the game does every few frames only.
    static const u32 dump_frames = [] {
        const char* env = Common::DiagEnv("SHADGT_FRAME_DUMP_FRAMES");
        return env && *env ? std::max(std::atoi(env), 1) : 1;
    }();
    static u32 frames_seen = 0;
    if (!frame_dump_collecting) {
        if ((dump_at >= 0 && now >= dump_at) || exposure_dump_requested || now_request ||
            debug_frame_dump_active) {
            frame_dump_collecting = true; // the next frame's targets are noted
            frame_dump_old.clear();
            frames_seen = 0;
#ifdef RYTY_GPU
            Native::g_watch_window = true; // FIX-153 (diagnosis)
#endif
        }
        return;
    }
    if (++frames_seen < (debug_frame_dump_active ? VideoCore::DebugFrameDumpFrames() : dump_frames)) {
        FrameDumpEvent(fmt::format("---- flip {} ----", frames_seen));
        return;
    }
    frame_dump_collecting = false;
    frame_dump_done = true;
#ifdef RYTY_GPU
    Native::g_watch_window = false;
    const char* const mode = native ? "native" : "old";
#else
    const char* const mode = "old";
#endif
    const auto dir = debug_frame_dump_active
                         ? debug_frame_dump_dir
                         : Common::FS::GetUserPath(Common::FS::PathType::LogDir) /
                               fmt::format("dump-{}-{}", mode,
                                           now_request    ? fmt::format("now{}", now_dumps)
                                           : dump_at >= 0 ? fmt::format("{:g}", dump_at)
                                                          : std::string{"exp"});
    now_request = false;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    FrameDumpWriteEvents(dir);
    frame_dump_mem_dir = dir; // FIX-153 (diagnosis)
    frame_dump_mem_wait = 0;
#ifdef RYTY_GPU
    if (native) {
        native->DumpFrame(dir);
        return;
    }
#endif
    // Copies recorded at the flip crashed the driver; the next draw writes them.
    frame_dump_dir = dir;
    frame_dump_write_old = true;
#endif
}

void Rasterizer::FrameDumpPass(const AmdGpu::Regs& regs, const RenderState& state,
                               const GraphicsPipeline* pipeline) {
    std::string text = "pass";
    for (u32 cb = 0; cb < state.num_color_attachments; ++cb) {
        const auto& attachment = state.color_attachments[cb];
        if (!attachment.image_view) {
            continue;
        }
        const auto& col_buf = regs.color_buffers[cb];
        const auto extent = liverpool->DrawCbExtent(cb);
        text += fmt::format(" c{}={:#x} {}x{} fmt {}/{}{}", cb, col_buf.Address(), extent.width,
                            extent.height, u32(col_buf.GetDataFmt()),
                            u32(col_buf.GetNumberFmt()), attachment.is_clear ? " CLEAR" : "");
        if (frame_dump_collecting && col_buf.Address() >= 0xf000000000 &&
            std::ranges::find(frame_dump_mem, col_buf.Address()) == frame_dump_mem.end()) {
            std::scoped_lock lock{frame_dump_mutex};
            frame_dump_mem.push_back(col_buf.Address()); // FIX-153 (diagnosis)
        }
        if (ExposureLogOn() && col_buf.Address() >= 0xf000000000 && extent.width == 64 &&
            extent.height == 16 && u32(col_buf.GetDataFmt()) == 12) {
            std::scoped_lock lock{exposure_mutex};
            if (exposure_targets.size() < 64) {
                exposure_targets.emplace_back(col_buf.Address(), exposure_flip);
            }
        }
    }
    const auto& db = state.depth_stencil_attachment;
    if (db.image_view) {
        text += fmt::format(" z={:#x} stencil={:#x} zw={:#x} sw={:#x} htile={:#x}{}{}",
                            regs.depth_buffer.DepthAddress(), regs.depth_buffer.StencilAddress(),
                            regs.depth_buffer.DepthWriteAddress(), regs.depth_buffer.StencilWriteAddress(),
                            regs.depth_htile_data_base.GetAddress(),
                            db.depth_clear ? fmt::format(" ZCLEAR {}", regs.depth_clear)
                                           : std::string{},
                            db.stencil_clear ? " SCLEAR" : "");
    }
    const auto extent_at = text.size();
    text += fmt::format(" | {}x{}", state.width, state.height);
    std::scoped_lock lock{frame_dump_mutex};
    if (TraceRange().first != TraceRange().second && text != trace_last_pass) {
        trace_last_pass = text;
        TraceText(text); // NAT-130
    }
    // DIAG-168 (diagnosis, SHADGT_TRACE_DRAWS=1): every draw into a traced pass, as below.
    static const bool trace_draws = [] {
        const char* env = Common::DiagEnv("SHADGT_TRACE_DRAWS");
        return env && env[0] == '1';
    }();
    bool traced_draw = false;
    if (trace_draws && TraceRange().first != TraceRange().second) {
        for (size_t at = text.find("0x"); at != std::string::npos; at = text.find("0x", at + 2)) {
            if (Traced(std::strtoull(text.c_str() + at + 2, nullptr, 16), 1)) {
                traced_draw = true;
                break;
            }
        }
    }
    if (!frame_dump_collecting && !traced_draw) {
        return;
    }
    // FIX-SGT-069: keep masked draws distinguishable in a capture even when they share
    // the opaque car's targets. Record the guest's sample-0 XY byte for each quad pixel.
    const auto [mask0, mask1] = regs.AaSampleMask();
    if (frame_dump_collecting && (mask0 != ~0u || mask1 != ~0u)) {
        std::string coverage = fmt::format(
            " aa_mask {:#010x} {:#010x} sample0_xy {:02x}/{:02x}/{:02x}/{:02x}",
            mask0, mask1, regs.reg_array[0xa2fe] & 0xff, regs.reg_array[0xa302] & 0xff,
            regs.reg_array[0xa306] & 0xff, regs.reg_array[0xa30a] & 0xff);
        if (pipeline) {
            const auto& stages = pipeline->GetStages();
            const auto* hull = stages[u32(Shader::SwStage::TessellationControl)];
            const auto* fragment = stages[u32(Shader::SwStage::Fragment)];
            coverage += fmt::format(" hs {:#x} fs {:#x} lds_mode {} raster_samples {}",
                                    hull ? hull->pgm_hash : 0, fragment ? fragment->pgm_hash : 0,
                                    pipeline->LdsEmulation(), pipeline->RasterSamples());
        }
#ifdef RYTY_GPU
        coverage += fmt::format(" smooth_ghost {}", RytyGhost::ShouldSmooth(regs));
#endif
        text.insert(extent_at, coverage);
    }
    // DIAG-203 (SHADGT_FRAME_DUMP_DRAWS=1): every draw gets its own line, not only a pass's first.
    static const bool every_draw = [] {
        const char* env = Common::DebugEnv("SHADGT_FRAME_DUMP_DRAWS");
        return env && env[0] == '1';
    }();
    if (!every_draw && frame_dump_collecting && !traced_draw && !frame_dump_events.empty() &&
        frame_dump_events.back().draws != 0 && frame_dump_events.back().key == text) {
        ++frame_dump_events.back().draws;
        return;
    }
    // NAT-118: how the pass's first draw tests and writes depth, and its programs.
    const auto& dc = regs.depth_control;
    u64 vs = 0, ps = 0;
    if (pipeline) {
        const auto& stages = pipeline->GetStages();
        const auto* v = stages[u32(Shader::SwStage::Vertex)];
        const auto* f = stages[u32(Shader::SwStage::Fragment)];
        vs = v ? v->pgm_hash : 0;
        ps = f ? f->pgm_hash : 0;
    }
    // NAT-125: the textures the pass's first draw samples (T# address and size, all stages).
    std::string sampled;
    if (pipeline) {
        for (const auto* stage : pipeline->GetStages()) {
            if (!stage) {
                continue;
            }
            for (const auto& image : stage->images) {
                if (image.is_written) {
                    continue;
                }
                const auto tsharp = image.GetSharp(*stage);
                sampled += fmt::format(" {:#x}:{}x{}m{}l{}", tsharp.Address(), tsharp.width + 1,
                                       tsharp.height + 1, tsharp.last_level - tsharp.base_level + 1,
                                       tsharp.last_array - tsharp.base_array + 1);
                // FIX-152 (diagnosis): format, tiling, type, depth and pitch.
                sampled += fmt::format("[d{} n{} t{} y{} z{} p{}]", u32(tsharp.GetDataFmt()),
                                       u32(tsharp.GetNumberFmt()), u32(tsharp.GetTileMode()),
                                       u32(tsharp.GetType()), tsharp.depth + 1,
                                       tsharp.pitch + 1);
            }
        }
    }
    std::string detail = fmt::format(
        "first draw: prim {} n {} z test {} write {} func {} stencil {} dbctl clear {}/{} "
        "vs {:#x} ps {:#x} tex{}",
        u32(regs.primitive_type), regs.num_indices, u32(dc.depth_enable),
        u32(dc.depth_write_enable), u32(dc.depth_func),
        u32(dc.stencil_enable), u32(regs.depth_render_control.depth_clear_enable),
        u32(regs.depth_render_control.stencil_clear_enable), vs, ps, sampled);
    const auto& viewport = regs.viewports[0];
    detail += fmt::format(" | viewport scale {},{},{} offset {},{},{} cull {}",
                          viewport.xscale, viewport.yscale, viewport.zscale,
                          viewport.xoffset, viewport.yoffset, viewport.zoffset,
                          u32(regs.polygon_control.CullingMode()));
    if (traced_draw) {
        const auto& blend = regs.blend_control[0];
        LOG_WARNING(Render_Vulkan, "DIAG-168: {} draw: {} blend {} {}/{}/{} {}/{}/{} mask {:#x} "
                    "(frame {})", text, detail, u32(blend.enable), u32(blend.color_src_factor),
                    u32(blend.color_func), u32(blend.color_dst_factor),
                    u32(blend.alpha_src_factor), u32(blend.alpha_func),
                    u32(blend.alpha_dst_factor), regs.color_target_mask.raw,
                    DebugState.GetFrameNum());
        if (!frame_dump_collecting) {
            return;
        }
        if (!frame_dump_events.empty() && frame_dump_events.back().draws != 0 &&
            frame_dump_events.back().key == text) {
            ++frame_dump_events.back().draws;
            return;
        }
    }
    frame_dump_events.push_back({std::move(text), std::move(detail), 1});
}

void Rasterizer::FrameDumpEvent(std::string text) {
    std::scoped_lock lock{frame_dump_mutex};
    if (TraceRange().first != TraceRange().second) {
        TraceText(text); // NAT-130
    }
    if (frame_dump_collecting) {
        frame_dump_events.push_back({std::move(text), {}, 0});
    }
}

std::pair<VAddr, VAddr> Rasterizer::TraceRange() {
    static const std::pair<VAddr, VAddr> range = [] {
        const char* env = Common::DiagEnv("SHADGT_TRACE_RANGE");
        if (!env || !*env) {
            return std::pair<VAddr, VAddr>{};
        }
        char* end = nullptr;
        const VAddr lo = std::strtoull(env, &end, 16);
        const VAddr hi = end && *end == '-' ? std::strtoull(end + 1, nullptr, 16) : lo + 1;
        return std::pair<VAddr, VAddr>{lo, std::max(hi, lo)};
    }();
    return range;
}

bool Rasterizer::TracedElsewhere(VAddr address, u64 size) {
    static const std::vector<std::pair<VAddr, VAddr>> ranges = [] {
        std::vector<std::pair<VAddr, VAddr>> list;
        const char* env = Common::DiagEnv("SHADGT_TRACE_RANGE");
        const char* at = env ? std::strchr(env, ',') : nullptr;
        while (at && *at == ',') {
            char* end = nullptr;
            const VAddr lo = std::strtoull(at + 1, &end, 16);
            const VAddr hi = end && *end == '-' ? std::strtoull(end + 1, &end, 16) : lo + 1;
            list.emplace_back(lo, std::max(hi, lo));
            at = end;
        }
        return list;
    }();
    for (const auto& [lo, hi] : ranges) {
        if (address < hi && address + std::max<u64>(size, 1) > lo) {
            return true;
        }
    }
    return false;
}

void Rasterizer::TraceText(const std::string& text) {
    // Any address in the text inside the range.
    for (size_t at = text.find("0x"); at != std::string::npos; at = text.find("0x", at + 2)) {
        const VAddr address = std::strtoull(text.c_str() + at + 2, nullptr, 16);
        if (Traced(address, 1)) {
            LOG_WARNING(Render_Vulkan, "NAT-130: {} (frame {})", text, DebugState.GetFrameNum());
            return;
        }
    }
}

void Rasterizer::FrameDumpDispatch(const Shader::Info& cs, const AmdGpu::ComputeProgram& program,
                                   bool indirect) {
    std::string text = indirect ? fmt::format("dispatch cs {:#x} indirect", cs.pgm_hash)
                                : fmt::format("dispatch cs {:#x} {}x{}x{}", cs.pgm_hash,
                                              program.dim_x, program.dim_y, program.dim_z);
    for (const auto& desc : cs.buffers) {
        if (!desc.IsSpecial() && desc.is_written) {
            const auto sharp = desc.GetSharp(cs);
            text += fmt::format(" writes {:#x}+{:#x}", sharp.base_address, sharp.GetSize());
        }
    }
    for (const auto& desc : cs.images) {
        if (desc.is_written) {
            const auto sharp = desc.GetSharp(cs);
            text += fmt::format(" stores {:#x} {}x{}", sharp.Address(), sharp.width + 1,
                                sharp.height + 1);
        }
    }
    // NAT-130: what it samples (after the outputs, so a trace of a range names the writer).
    for (const auto& desc : cs.images) {
        if (!desc.is_written) {
            const auto sharp = desc.GetSharp(cs);
            text += fmt::format(" | reads {}x{}m{}l{} at {:x}", sharp.width + 1, sharp.height + 1,
                                sharp.last_level - sharp.base_level + 1,
                                sharp.last_array - sharp.base_array + 1, sharp.Address());
        }
    }
    FrameDumpEvent(std::move(text));
}

void Rasterizer::FrameDumpWriteEvents(const std::filesystem::path& dir) {
    std::scoped_lock lock{frame_dump_mutex};
    if (std::FILE* file = std::fopen((dir / "events.txt").string().c_str(), "w")) {
        for (const auto& [text, detail, draws] : frame_dump_events) {
            if (draws != 0) {
                std::fprintf(file, "%s | %u draws | %s\n", text.c_str(), draws, detail.c_str());
            } else {
                std::fprintf(file, "%s\n", text.c_str());
            }
        }
        std::fclose(file);
    }
    frame_dump_events.clear();
}

void Rasterizer::FrameDumpWriteOld() {
    frame_dump_write_old = false;
    u32 index = 0, written = 0;
    for (const auto& [id, uid] : frame_dump_old) {
        const u32 order = index++;
        if (!texture_cache.IsImageAlive(id, uid)) {
            continue;
        }
        const auto& info = texture_cache.GetImage(id).info;
        if (info.num_samples > 1) {
            LOG_WARNING(Render_Vulkan, "NAT-116: {:#x} {}x{} has {} samples, not dumped",
                        info.guest_address, info.size.width, info.size.height, info.num_samples);
            continue;
        }
        if (texture_cache.DumpImage(
                id, frame_dump_dir / fmt::format("{:03}_{:x}_{}x{}_{}{}.bin", order,
                                                 info.guest_address, info.size.width,
                                                 info.size.height, u32(info.pixel_format),
                                                 info.props.is_depth ? "_depth" : ""))) {
            ++written;
        }
    }
    LOG_WARNING(Render_Vulkan, "NAT-116: {} of {} render targets of the frame dumped to {}",
                written, frame_dump_old.size(), frame_dump_dir.string());
    frame_dump_old.clear();
    // NAT-123: the GPU-written textures the frame sampled, and the image each one read.
    std::string list;
    u32 textures = 0;
    for (const auto& [key, id, uid] : frame_dump_textures) {
        if (!texture_cache.IsImageAlive(id, uid)) {
            continue;
        }
        const auto& info = texture_cache.GetImage(id).info;
        list += fmt::format("{} -> image {:#x} {}x{} mips {} layers {} {}{}\n", key,
                            info.guest_address, info.size.width, info.size.height,
                            info.resources.levels, info.resources.layers,
                            vk::to_string(info.pixel_format),
                            info.num_samples > 1 ? " (multisampled, not dumped)" : "");
        if (info.num_samples == 1 &&
            u64(info.size.width) * info.size.height <= 4096ull * 4096 &&
            texture_cache.DumpImage(id, frame_dump_dir / fmt::format("tex_{}{}.bin", key,
                                                                     info.props.is_depth
                                                                         ? "_depth"
                                                                         : ""))) {
            ++textures;
        }
    }
    if (std::FILE* file = std::fopen((frame_dump_dir / "textures.txt").string().c_str(), "w")) {
        std::fwrite(list.data(), 1, list.size(), file);
        std::fclose(file);
    }
    LOG_WARNING(Render_Vulkan, "NAT-123: {} GPU-written textures of the frame dumped", textures);
    frame_dump_textures.clear();
}

std::string Rasterizer::FrameDumpTextureKey(const VideoCore::ImageInfo& info) {
    return fmt::format("{:x}_{}x{}_m{}_l{}_f{}", info.guest_address, info.size.width,
                       info.size.height, info.resources.levels, info.resources.layers,
                       u32(info.pixel_format));
}

#ifdef RYTY_GPU
bool Rasterizer::NativeInlineWrite(VAddr address, std::span<const u8> data) {
    return native && native->InlineWrite(address, data);
}
#endif

void Rasterizer::InlineDeferredWrite(VAddr address, std::span<const u8> data) {
#ifdef RYTY_GPU
    if (native) {
        return; // NAT-100: native mode writes WRITE_DATA on the GPU in order (NativeInlineWrite)
    }
#endif
    // FIX-019: hardware performs WRITE_DATA in command order, so work after it reads the new
    // value. A deferred write reaches guest memory only after the GPU completes, through the
    // backing (no write fault, so nothing uploads it), and the GPU copy kept the old value for
    // every later draw and dispatch: counters and tables reset that way stayed stale.
    // -DisablePerf 30 restores the old behavior.
    static const bool enabled = Common::PerfFeatureEnabled(30);
    constexpr u64 TrackedAddressLimit = 1ULL << VideoCore::MemoryTracker::MAX_CPU_PAGE_BITS;
    if (!enabled || data.empty() || address % 4 != 0 || data.size() % 4 != 0 ||
        data.size() > 65536 || address + data.size() > TrackedAddressLimit ||
        !IsMapped(address, data.size())) {
        return;
    }
    static std::atomic<u64> count{};
    if (const u64 n = ++count; n <= 40 || n % 1000 == 0) {
        u32 first = 0;
        std::memcpy(&first, data.data(), sizeof(first));
        LOG_WARNING(Render_Vulkan,
                    "FIX-019: deferred WRITE_DATA {} at {:#x}+{:#x} (first dword {:#x}) written to "
                    "the GPU copy in order; GPU-modified={}",
                    n, address, data.size(), first,
                    buffer_cache.IsRegionGpuModified(address, data.size()));
    }
    buffer_cache.InlineGuestWrite(address, data);
}

std::optional<u32> Rasterizer::PendingFenceDword(VAddr address) {
    // PERF-014: GPU work that waits on a fence the command thread has already processed runs
    // after the fenced work in the one Vulkan queue, so a GPU-side wait that the fence's value
    // satisfies needs no CPU-side wait for GPU completion. This is the order the emulator
    // already relies on when fences are not deferred.
    std::scoped_lock lk{deferred_fences_mutex};
    for (const auto& [fence_address, bytes] : pending_fence_bytes) {
        if (address >= fence_address && address + sizeof(u32) <= fence_address + bytes.size()) {
            u32 value;
            std::memcpy(&value, bytes.data() + (address - fence_address), sizeof(u32));
            return value;
        }
    }
    return std::nullopt;
}

void Rasterizer::TookPendingFence(VAddr address, u32 guest_queue) {
#ifdef RYTY_GPU
    if (!native) {
        return;
    }
    FenceSide side{};
    {
        std::scoped_lock lk{deferred_fences_mutex};
        if (pending_fence_side.empty()) {
            return;
        }
        for (const auto& [fence_address, at] : pending_fence_side) {
            if (address >= fence_address && address < fence_address + sizeof(u64)) {
                side = at;
                break;
            }
        }
    }
    // The queue that signaled goes on where its jobs are: in order there, and in the main list after them (MainJob).
    if (side.value != 0 && side.guest_queue != guest_queue) {
        native->MainAfterSide(side.value);
    }
#endif
}

std::atomic<u64> g_defer_readbacks{};

std::atomic<u64> g_defer_address{};

std::atomic<u64> g_defer_order{};

std::atomic<u64> g_defer_unflushed{};


void Rasterizer::RecordDeferredFenceLatency(std::chrono::steady_clock::time_point deferred_at) {
#ifndef NDEBUG
    // DIAG-015: how long the guest waits on a deferred fence, reported every 2 seconds.
    const auto now = std::chrono::steady_clock::now();
    const u64 latency_us =
        std::chrono::duration_cast<std::chrono::microseconds>(now - deferred_at).count();
    std::scoped_lock lk{deferred_fences_mutex};
    auto& stats = deferred_fence_stats;
    if (stats.count == 0 && stats.window_start == std::chrono::steady_clock::time_point{}) {
        stats.window_start = now;
        stats.window_frame = u64(DebugState.GetFrameNum());
    }
    ++stats.count;
    stats.total_us += latency_us;
    stats.max_us = std::max(stats.max_us, latency_us);
    if (now - stats.window_start >= std::chrono::seconds{2}) {
        const u64 frames = u64(DebugState.GetFrameNum()) - stats.window_frame;
        LOG_WARNING(
            Render_Vulkan,
            "Deferred fences: {} in {} frames, latency avg {:.2f} ms max {:.2f} ms; DIAG-068: "
            "deferred for image readbacks {}, same address {}, behind an earlier one {}; FIX-070: "
            "{} small readbacks without a fence; D5: {} without a submit of their own",
            stats.count, frames, stats.total_us / 1000.0 / stats.count, stats.max_us / 1000.0,
            g_defer_readbacks.exchange(0), g_defer_address.exchange(0), g_defer_order.exchange(0),
            background_readbacks.exchange(0), g_defer_unflushed.exchange(0));
        stats = {};
        stats.window_start = now;
        stats.window_frame = u64(DebugState.GetFrameNum());
    }
#endif
}

void Rasterizer::SubmitChunkIfNeeded() {
    // PERF-003: with readback on, the guest waits for GPU completion at fences. Submitting in
    // chunks lets the GPU run the frame while it is still being recorded.
    // PERF-007: chunks only help while a fence will wait for GPU completion, that is while
    // readbacks or deferred fences are pending. Otherwise each extra submit is pure overhead
    // (about 14% of the GPU thread in GT Sport), so batch normally.
    static constexpr u32 DrawsPerSubmit = 128;
    // PERF-059 (experiment, SHADGT_CHUNK_DRAWS=N): submit every N draws whatever is pending. GT
    // Sport waits for each submission's GPU completion before it submits the next (DIAG-051), so
    // GPU work that starts only after the whole submission is recorded adds to every frame.
    static const u32 always_chunk = [] {
        const char* env = std::getenv("SHADGT_CHUNK_DRAWS");
        return env && *env ? static_cast<u32>(std::strtoul(env, nullptr, 10)) : 0u;
    }();
    if (always_chunk != 0) {
        if (++draws_since_submit >= always_chunk) {
            draws_since_submit = 0;
            scheduler.Flush();
        }
        return;
    }
    if (!texture_cache.ReadbackLinearImages()) {
        return;
    }
    if (++draws_since_submit < DrawsPerSubmit) {
        return;
    }
    // PERF-016: a CPU access that drains the GPU waits for everything recorded so far. While
    // such drains keep happening (GT Sport: once per race frame), submitting in chunks lets the
    // GPU run ahead so less is left to wait for.
    static const bool chunk_for_drains = Common::PerfFeatureEnabled(16);
    if (deferred_fences.load() == 0 && !texture_cache.HasPendingReadbacks() &&
        !(chunk_for_drains && buffer_cache.DrainedRecently())) {
        return;
    }
    draws_since_submit = 0;
    scheduler.Flush();
}

void Rasterizer::FlushForDeferredFences() {
    // A GPU-side wait may depend on a deferred fence (directly or through the guest CPU). Submit
    // any recorded work so the deferred operations can complete instead of deadlocking.
    if (deferred_fences.load() != 0) {
        scheduler.Flush();
#ifdef RYTY_GPU
        if (native && NativeFenceBatchInterval() > 0) last_native_fence_submit_ns.store(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count(),
            std::memory_order_relaxed);
#endif
    }
}

} // namespace Vulkan
