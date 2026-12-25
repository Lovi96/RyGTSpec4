// REFACTOR-SGT-308: PipelineCache's graphics and compute pipeline lookup, moved from vk_pipeline_cache.cpp.
#include "video_core/renderer_vulkan/vk_pipeline_cache_internal.h"

namespace Vulkan {


static void NoteSkippedDraw() {
    g_last_skip_ns.store(std::chrono::steady_clock::now().time_since_epoch().count(),
                         std::memory_order_relaxed);
}

const GraphicsPipeline* PipelineCache::GetGraphicsPipelineUnlocked(
    const DrawIndirectParams params, std::unique_lock<LookupLock>& lock) {
    ASSERT(lock.owns_lock());
    static const bool enabled = [] {
        const char* value = std::getenv("SHADGT_ONE_OFF_UNLOCKED");
        return !value || value[0] != '0';
    }();
    if (!enabled) return GetGraphicsPipeline(params);
    auto* previous = std::exchange(t_required_lookup_lock, &lock);
    SCOPE_EXIT {
        t_required_lookup_lock = previous;
        unlocked_translations.clear();
        unlocked_listings.clear();
    };
    for (u32 attempt = 0; attempt < 8; ++attempt) {
        unlocked_translations.clear();
        unlocked_listings.clear();
        const auto* pipeline = GetGraphicsPipeline(params);
        if (pipeline || (unlocked_translations.empty() && unlocked_listings.empty())) return pipeline;
        // Speculative and legacy modes use shared lookup state and may not cross an unlock.
        if (!CanUnlockRequired(regs_override != nullptr, force_legacy, fallback_nested,
                               defer_misses)) {
            t_required_lookup_lock = nullptr;
            return GetGraphicsPipeline(params);
        }
        auto jobs = std::move(unlocked_translations);
        auto listings = std::move(unlocked_listings);
        t_required_lookup_lock = nullptr;
        WaitOutsideLookup(lock, unlocked_required_waits, [&] {
            Common::GuestClock::CompilePause pause{Common::GuestClock::HoldSite::LookupTranslations};
            for (const auto& job : jobs) {
                std::unique_lock job_lock{job->mutex};
                job->cv.wait(job_lock, [&] { return job->done.load(); });
            }
            for (const auto& listing : listings) listing.wait();
        });
        t_required_lookup_lock = &lock;
    }
    // Bounded retries: preserve the preexisting required-draw fallback.
    t_required_lookup_lock = nullptr;
    return GetGraphicsPipeline(params);
}

const GraphicsPipeline* PipelineCache::GetGraphicsPipeline(const DrawIndirectParams params) {
    // PERF-SGT-337: the catch-up's windows are a quarter of a second and more, and the race's
    // own state (PERF-GTS-494) applies within a stride of draws instead of at the next one.
    if (catch_up_poll.Due()) {
        UpdateCatchUp(std::chrono::steady_clock::now());
    }
#ifndef NDEBUG
    ReportSkippedBuilds(std::chrono::steady_clock::now()); // DIAG-GT7-012 (port)
#endif
    // PERF-034: builds for the upcoming draws the command thread read ahead start first.
    BuildQueuedStates(params, false);
    // PERF-038: then, while no draw waits for pipelines, stored ones go to the background.
    InstallPrewarmed();
    S().draw_indirect_params = params;
    ++draws_since_scan;
    // FIX-078: missing translations of this draw's stages are queued together first; then the
    // draws after it are read and their shaders queued too, and the key is made again, waiting
    // for the workers' results (the slowest one, not their sum).
#ifdef SHADGT_DIAGNOSTICS
    const u64 lookup_start = Common::PhaseTimer::ReadTsc(); // FIX-SGT-094 (NoteNullDraw)
#endif
    defer_misses = AsyncTranslation();
    deferred_miss = false;
    fallback_miss = false;
    translation_skipped = false; // SHD-005
    bool key_valid = RefreshGraphicsKey();
    // D10: a new translation this draw needs is being made; the old renderer's draw it.
    if (!key_valid && fallback_miss) {
        fallback_nested = true;
        force_legacy = true;
        const bool legacy_valid = RefreshGraphicsKey() && !S().legacy_failed;
        force_legacy = false;
        const GraphicsPipeline* legacy = legacy_valid ? PipelineForCurrentKey(params) : nullptr;
#ifndef NDEBUG
        ++(legacy ? legacy_stats.fallback_ok : legacy_stats.fallback_none);
#endif
        ReportLegacy();
        if (legacy) {
            fallback_nested = false;
            return legacy;
        }
        // No old translations: the usual way (the queued translations are taken when ready).
        deferred_miss = false;
        key_valid = RefreshGraphicsKey();
    }
    struct NestedReset {
        bool& flag;
        ~NestedReset() {
            flag = false;
        }
    } nested_reset{fallback_nested};
    // One stage is queued per pass (a stage's start bindings follow from the stages before it);
    // the read-ahead runs once, after the first.
    for (u32 pass = 0; !key_valid && deferred_miss && pass < 6; ++pass) {
        if (pass == 0) {
            liverpool->ReadAheadNow();
            BuildQueuedStates(params, false);
            S().draw_indirect_params = params;
        }
        deferred_miss = false;
        key_valid = RefreshGraphicsKey();
        if (!key_valid && t_required_lookup_lock &&
            (!unlocked_translations.empty() || !unlocked_listings.empty())) break;
        if (!key_valid && translation_skipped) {
            break; // SHD-005
        }
    }
    defer_misses = false;
    if (!key_valid && t_required_lookup_lock &&
        (!unlocked_translations.empty() || !unlocked_listings.empty())) {
        deferred_miss = false;
        return nullptr;
    }
    if (!key_valid && translation_skipped) {
        // SHD-005: skipped while its shaders translate; a later draw takes them.
        deferred_miss = false;
        translation_skipped = false;
#ifndef NDEBUG
        ++async_stats.skipped_translating;
#endif
        NoteSkippedDraw();
#ifdef SHADGT_DIAGNOSTICS
        NoteNullDraw(lookup_start);
#endif
        return nullptr;
    }
    if (!key_valid && deferred_miss) {
        deferred_miss = false;
        key_valid = RefreshGraphicsKey();
    }
    if (!key_valid) {
#ifdef SHADGT_DIAGNOSTICS
        NoteNullDraw(lookup_start);
#endif
        return nullptr;
    }
    {
        // DIAG-225 (port, diagnosis, SHADGT_DIAG_AA_MASK): draws with no pixel shader while
        // PA_SC_AA_MASK hides pixels (the quad sample mask is applied in the pixel shader only).
        static const bool diag = Common::DiagEnv("SHADGT_DIAG_AA_MASK") != nullptr;
        const auto& r = Regs();
        if (diag && !S().infos[u32(Shader::SwStage::Fragment)] &&
            (r.reg_array[0xa30e] != ~0u || r.reg_array[0xa30f] != ~0u)) {
            static std::atomic<u32> counter{};
            const u32 count = ++counter;
            if (count <= 30 || count % 500 == 0) {
                LOG_WARNING(Render_Vulkan,
                            "DIAG-225: draw {} with no pixel shader under AA mask {:08x} {:08x}, "
                            "depth write {}, depth test {}",
                            count, r.reg_array[0xa30e], r.reg_array[0xa30f],
                            u32(r.depth_control.depth_write_enable),
                            u32(r.depth_control.depth_enable));
            }
        }
    }
#ifndef NDEBUG
    // A normal key may be replaced by a legacy fallback before PipelineForCurrentKey.
    if (!regs_override) if (auto* trace = KeyTrace()) trace->Actual(S().graphics_key);
#endif
    if (regs_override == nullptr && stale_ahead_poll.Due()) { // PERF-SGT-337
        const auto now = std::chrono::steady_clock::now();
        if (now - stale_ahead_checked >= std::chrono::seconds{2}) {
            stale_ahead_checked = now;
            ExpireStaleAheadBuilds(pending_builds, S().graphics_key, now);
            // FIX-SGT-277: async builds no draw asked for lately. SHADGT_ASYNC_BUILD_IDLE_S
            // (10 by default; 0 keeps them all, as before).
            static const auto async_idle = [] {
                const char* env = std::getenv("SHADGT_ASYNC_BUILD_IDLE_S");
                return std::chrono::milliseconds{
                    (env && *env ? std::max<long long>(0, std::strtoll(env, nullptr, 10)) : 10) * 1000};
            }();
            // FEAT-SGT-385: the preparation tour's builds are made for no later draw: a car it
            // loaded is gone after a second or so, and its builds wait behind hundreds of others
            // (863 queued in a showroom pass, 2026-12-07; 188 dropped). None is dropped from the
            // tour's start until the builds queued meanwhile are done.
            static bool tour_builds = false;
            if (RytyPrepareTourBusy()) {
                tour_builds = true;
            } else if (tour_builds && g_build_jobs.load(std::memory_order_relaxed) == 0) {
                tour_builds = false;
            }
            if (g_tour_yields.exchange(tour_builds, std::memory_order_relaxed) != tour_builds && build_workers) {
                build_workers->NotifyAll(); // the queue's order changed
            }
            if (const auto dropped = tour_builds ? 0
                                                 : ExpireIdleAsyncBuilds(pending_builds, S().graphics_key, now, async_idle)) {
                static std::atomic<u64> total{};
                static std::chrono::steady_clock::time_point last_log{};
                total += dropped;
                if (now - last_log >= std::chrono::seconds{10}) {
                    last_log = now;
                    LOG_INFO(Render_Vulkan,
                             "FIX-SGT-277: {} pipeline builds dropped, no draw asked for them for {} s "
                             "({} in all; {} build jobs left)",
                             dropped, async_idle.count() / 1000, total.load(),
                             g_build_jobs.load(std::memory_order_relaxed));
                }
            }
        }
    }
    // D10: a key of new translations whose pipeline is not built yet. It is built in the
    // background; meanwhile the draw uses the key made of the old renderer's translations.
    if (legacy_fallback && !MenusWait() && !fallback_nested && !S().key_uses_legacy && regs_override == nullptr &&
        !graphics_pipelines.contains(S().graphics_key)) {
        const auto pending = pending_builds.find(S().graphics_key);
        const bool ready = pending != pending_builds.end() &&
                           pending->second->done.wait_for(std::chrono::seconds{0}) ==
                               std::future_status::ready;
        if (!ready && S().graphics_key.num_color_attachments <= AmdGpu::NUM_COLOR_BUFFERS) {
            if (pending == pending_builds.end()) {
                auto build = StartPipelineBuild(false);
                build->async = true;
                pending_builds[S().graphics_key] = build;
            }
            fallback_nested = true;
            force_legacy = true;
            const bool legacy_valid = RefreshGraphicsKey() && !S().legacy_failed;
            force_legacy = false;
            const GraphicsPipeline* legacy =
                legacy_valid ? PipelineForCurrentKey(params) : nullptr;
            fallback_nested = false;
#ifndef NDEBUG
            ++(legacy ? legacy_stats.fallback_ok
                      : legacy_valid ? legacy_stats.fallback_unbuilt : legacy_stats.fallback_none);
#endif
            ReportLegacy();
            if (legacy) {
                return legacy;
            }
            // No old translations for every stage: the new key again, the usual way.
            if (!RefreshGraphicsKey()) {
                return nullptr;
            }
        }
    }
    return PipelineForCurrentKey(params);
}

namespace {
// NAT-031: a job thread's own copies of the infos it matches (MatchInfo).
struct JobInfoCopy {
    u64 identity{};
    std::unique_ptr<Shader::Info> info;
};
thread_local std::unordered_map<const Shader::Info*, JobInfoCopy> t_job_info_copies;
} // namespace

const GraphicsPipeline* PipelineCache::LookupBuiltPipeline(const DrawIndirectParams params) {
    // NAT-031: the key is computed in this thread's own scratch; the cache's own (the threads
    // above's last selection) is not touched.
    static thread_local KeyScratch scratch;
    // FIX-SGT-148 (RyGT #72): programs come and go, so the copies are not kept forever; they are
    // dropped here, before any stage is matched. MatchInfo dropped them itself once there were
    // 8192, in the middle of a lookup: the stages bound before it (the pixel shader first)
    // pointed at freed infos, and PrepareJobDraw's StageHash read their user data through a
    // null pointer (GT Sport, Prepare0, read of 0x0 at a race start). The last lookup's infos
    // are valid only until the next one (JobInfos), so nothing still in use is dropped.
    if (t_job_info_copies.size() > 8192) {
        t_job_info_copies.clear();
    }
    KeyScratch* const saved = std::exchange(t_scratch, &scratch);
    t_lookup_only = true;
    scratch.draw_indirect_params = params;
    scratch.lookup_miss = nullptr;
    const GraphicsPipeline* found = nullptr;
    if (RefreshGraphicsKey()) {
        if (const auto it = graphics_pipelines.find(scratch.graphics_key);
            it != graphics_pipelines.end()) {
            found = it->second.get();
            found->NoteRetentionUse(std::chrono::steady_clock::now());
        }
        if (!found) {
            scratch.lookup_miss = "pipeline not built";
        }
    } else if (!scratch.lookup_miss) {
        scratch.lookup_miss = "no key (unsupported state or hull constants)";
    }
    t_lookup_only = false;
    t_scratch = saved;
    t_job_infos = &scratch.infos;
    // The miss reason is read through LookupMiss() on this thread right after: keep it.
    t_last_miss = scratch.lookup_miss;
    return found;
}

Shader::Info& PipelineCache::MatchInfo(const Shader::Info& cached) {
    // FIX-SGT-148: trimmed at the start of LookupBuiltPipeline, never during a lookup.
    auto& copy = t_job_info_copies[&cached];
    if (!copy.info || copy.identity != cached.identity) {
        copy.info = std::make_unique<Shader::Info>(cached);
        copy.identity = cached.identity;
    }
    return *copy.info;
}

const GraphicsPipeline* PipelineCache::PipelineForCurrentKey(const DrawIndirectParams params) {
#ifndef NDEBUG
    if (!regs_override) if (auto* trace = KeyTrace()) trace->Actual(S().graphics_key);
#endif
    if (S().graphics_key.num_color_attachments > AmdGpu::NUM_COLOR_BUFFERS) {
        LOG_WARNING(Render_Vulkan, "Skipping draw with {} color attachments (MRT mask={:#x})",
                    S().graphics_key.num_color_attachments, S().graphics_key.mrt_mask);
        return nullptr;
    }
    for (u32 cb = 0; cb < S().graphics_key.num_color_attachments; ++cb) {
        const auto& color_buffer = S().graphics_key.color_buffers[cb];
        if (color_buffer.data_format != AmdGpu::DataFormat::FormatInvalid &&
            Vulkan::LiverpoolToVK::TrySurfaceFormat(
                color_buffer.data_format, color_buffer.num_format) == vk::Format::eUndefined) {
            LOG_WARNING(Render_Vulkan,
                        "Skipping draw with unsupported color target {} format: data={}, number={}",
                        cb, static_cast<u32>(color_buffer.data_format),
                        static_cast<u32>(color_buffer.num_format));
            return nullptr;
        }
    }
    // PERF-GT7-017: avoid creating and erasing a placeholder for each draw while
    // its optional asynchronous pipeline is still building. Required draws and
    // completed builds continue through the normal lookup and installation path.
    if (CompileMode() == 2 && !graphics_pipelines.contains(S().graphics_key)) {
        const auto pending = pending_builds.find(S().graphics_key);
        if (pending != pending_builds.end() && pending->second->async &&
            pending->second->done.wait_for(std::chrono::microseconds{0}) !=
                std::future_status::ready &&
            !LegacyWaits() && !WritesMemory(S().infos) && !NeverSkipped(S().infos) &&
            !MenusWait() && !WaitForStored(pending->second)) { // PERF-GT7-810
#ifndef NDEBUG
            ++async_stats.skipped_draws;
#endif
            NoteSkippedDraw();
            NoteAsyncSkip(pending->second, true);
            return nullptr;
        }
    }
    const auto [it, is_new] = graphics_pipelines.try_emplace(S().graphics_key);
    if (is_new) {
        const auto pipeline_hash = std::hash<GraphicsPipelineKey>{}(S().graphics_key);
        // An async draw retries an empty map slot until its existing build completes.
        // Do not repeat new-key diagnostics (or megabytes of logs) for those polls.
        if (!pending_builds.contains(S().graphics_key)) {
            LOG_INFO(Render_Vulkan, "Compiling graphics pipeline {:#x}", pipeline_hash);
#ifndef NDEBUG
            // DIAG-050: the parts of new keys of tessellated pipelines (GT Sport's race summary built
            // hundreds of keys for the same few programs).
            // DIAG-051: which part of a new key differs from the last key with the same stages
            // (GT Sport's race summary asks for thousands of new pipelines).
            {
                static std::unordered_map<u64, GraphicsPipelineKey> last_by_stages;
                static std::unordered_map<std::string, u32> diff_counts;
                static u32 keys_seen = 0;
                const u64 stages_hash = XXH3_64bits(S().graphics_key.stage_hashes.data(),
                                                    sizeof(S().graphics_key.stage_hashes));
                auto [prev, first] = last_by_stages.try_emplace(stages_hash, S().graphics_key);
                std::string fields = first ? "new stages" : "";
                if (!first) {
                    const auto& a = prev->second;
                    const auto& b = S().graphics_key;
                    const auto differs = [&](const auto& x, const auto& y) {
                        return std::memcmp(&x, &y, sizeof(x)) != 0;
                    };
                    const auto add = [&](const char* name) {
                        fields += fields.empty() ? name : std::string(",") + name;
                    };
                    if (differs(a.vertex_buffer_formats, b.vertex_buffer_formats)) add("vtx");
                    if (a.patch_control_points != b.patch_control_points) add("pcp");
                    if (a.num_color_attachments != b.num_color_attachments) add("ncb");
                    if (differs(a.color_buffers, b.color_buffers)) add("cb");
                    if (differs(a.blend_controls, b.blend_controls)) add("blend");
                    if (differs(a.write_masks, b.write_masks)) add("mask");
                    if (differs(a.cb_shader_mask, b.cb_shader_mask)) add("shmask");
                    if (a.logic_op != b.logic_op) add("logic");
                    if (a.num_samples != b.num_samples || a.depth_samples != b.depth_samples ||
                        differs(a.color_samples, b.color_samples)) add("samples");
                    if (a.mrt_mask != b.mrt_mask) add("mrt");
                    if (a.z_format != b.z_format || a.stencil_format != b.stencil_format ||
                        a.depth_clamp_enable != b.depth_clamp_enable) add("depth");
                    if (a.prim_type != b.prim_type || a.polygon_mode != b.polygon_mode ||
                        a.clip_space != b.clip_space || a.provoking_vtx_last != b.provoking_vtx_last ||
                        a.depth_clip_enable != b.depth_clip_enable) add("raster");
                    if (fields.empty()) {
                        add("padding");
                        static u32 logged = 0;
                        if (logged++ < 10) {
                            const auto* x = reinterpret_cast<const u8*>(&a);
                            const auto* y = reinterpret_cast<const u8*>(&b);
                            std::string offsets;
                            for (size_t i = 0; i < sizeof(GraphicsPipelineKey); ++i) {
                                if (x[i] != y[i]) {
                                    offsets += fmt::format(" {}:{:02x}/{:02x}", i, x[i], y[i]);
                                }
                            }
                            LOG_WARNING(Render_Vulkan,
                                        "DIAG-051: keys differ only outside named fields (size {}, "
                                        "color_buffers at {}, mrt_mask at {}):{}",
                                        sizeof(GraphicsPipelineKey),
                                        offsetof(GraphicsPipelineKey, color_buffers),
                                        offsetof(GraphicsPipelineKey, mrt_mask), offsets);
                        }
                    }
                    prev->second = S().graphics_key;
                }
                ++diff_counts[fields];
                if (++keys_seen % 250 == 0) {
                    std::string summary;
                    for (const auto& [name, count] : diff_counts) {
                        summary += fmt::format(" {}={}", name, count);
                    }
                    LOG_WARNING(Render_Vulkan, "DIAG-051: {} new keys; differences from the last "
                                "key with the same stages:{}", keys_seen, summary);
                }
            }
            // SHADGT_LOG_KEYS=1 logs every new key the same way (up to 5000).
            static const bool log_all_keys = [] {
                const char* env = std::getenv("SHADGT_LOG_KEYS");
                return env && env[0] == '1';
            }();
            if (log_all_keys ||
                S().graphics_key.stage_hashes[u32(Shader::SwStage::TessellationControl)] != 0) {
                static std::atomic<u32> logged{};
                if (const u32 n = ++logged; n <= (log_all_keys ? 5000u : 80u)) {
                    const auto& k = S().graphics_key;
                    const auto part = [](const auto& field) {
                        return XXH3_64bits(&field, sizeof(field)) & 0xffff;
                    };
                    LOG_WARNING(Render_Vulkan,
                                "DIAG-050: new key {} {:#x}: stages {:#x} {:#x} {:#x} {:#x} {:#x}; "
                                "pcp {} prim {} vtx {:#x} cb {:#x} blend {:#x} mask {:#x} "
                                "shmask {:#x} samples {} {} mrt {:#x} z {} clip {}; all {:#x}",
                                n, pipeline_hash, k.stage_hashes[0], k.stage_hashes[1],
                                k.stage_hashes[2], k.stage_hashes[3], k.stage_hashes[4],
                                k.patch_control_points,
                                u32(k.prim_type), part(k.vertex_buffer_formats), part(k.color_buffers),
                                part(k.blend_controls), part(k.write_masks), part(k.cb_shader_mask),
                                k.num_samples, k.depth_samples, k.mrt_mask, u32(k.z_format),
                                u32(k.depth_clip_enable),
                                XXH3_64bits(&k, sizeof(k)) & 0xffffff);
                }
            }

#endif
        }

        GraphicsPipeline::SerializationSupport sdata{};
        // PERF-019: the pipeline may already be building from an earlier read-ahead. If not,
        // it starts building now, and the draws after it are read for more new pipelines to
        // build at the same time on other cores.
        std::shared_ptr<PipelineBuild> build;
        bool predicted = false;
        auto pending = pending_builds.find(S().graphics_key);
        if (pending != pending_builds.end() && pending->second->libraries_only) {
            // FEAT-GTS-470: a precompile build of the stage libraries only has no pipeline to
            // draw with: dropped (or left to finish) and this draw builds its own as usual.
            if (CancelBuild(*pending->second) ||
                pending->second->done.wait_for(std::chrono::seconds{0}) ==
                    std::future_status::ready) {
                pending_builds.erase(pending);
            }
            pending = pending_builds.end();
        }
        if (pending != pending_builds.end() &&
            (pending->second->preloading || pending->second->async)) {
            auto stored = pending->second;
            // PERF-GT7-810: a preload not finished yet; one a draw queued was waited for above.
            if (stored->preloading && !stored->async && CompileMode() == 2) WaitForStored(stored);
            if (stored->done.wait_for(stored->async ? QuickWait() : std::chrono::microseconds{0}) ==
                std::future_status::ready) {
                stored->done.get();
                // PERF-038: built in the background before the draw needed it; no miss.
                pending_builds.erase(pending);
                stored->pipeline->SetStageInfos(S().infos);
                sdata = stored->sdata;
                it.value() = std::move(stored->pipeline);
#ifndef NDEBUG
                ++(stored->async ? async_stats.installed : prewarm_stats.hits);
#endif
                // Stored again, so the next session builds it among the first.
                if (!S().key_uses_legacy) {
                    RegisterPipelineData(S().graphics_key, pipeline_hash, sdata);
                }
                retention_now = std::chrono::steady_clock::now();
                pipeline_last_use[it->second.get()] = retention_now;
                return it->second.get();
            }
            if ((stored->async || (CompileMode() == 2 && AsyncPipelines())) &&
                !LegacyWaits() && !WritesMemory(S().infos) && !NeverSkipped(S().infos) &&
                !MenusWait()) {
                // PERF-076: still building; this draw is skipped, the next ones look again.
                graphics_pipelines.erase(it);
#ifndef NDEBUG
                ++async_stats.skipped_draws;
#endif
                NoteSkippedDraw(); // PERF-103
                NoteAsyncSkip(stored, true);
                if (wait_for_shaders && OneOffBounded()) {
                    skipped_build = stored; // FIX-GTS-517: waited for with a deadline
                }
                return nullptr;
            }
            if (!(t_required_lookup_lock &&
                  CanUnlockRequired(regs_override != nullptr, force_legacy, fallback_nested,
                                    defer_misses) && PreservesDepthOutput()) &&
                CancelBuild(*stored)) {
                // Not started in the background yet: built now the usual way.
                pending_builds.erase(pending);
                pending = pending_builds.end();
#ifndef NDEBUG
                ++prewarm_stats.cancelled;
#endif
            }
        }
        if (build_workers && CompileMode() != 2) {
            build_workers->PauseBackground(std::chrono::steady_clock::now() +
                                           std::chrono::seconds{2});
        }
        ++Common::GetWorkCounters().pipelines_compiled;
        last_pipeline_miss = std::chrono::steady_clock::now();
        GraphicsPipeline::NotePipelineMiss();
        // PERF-109 (WillScarlettOhara, PERF-GT7-025): builds for draws that go on
        // run in draw order, after waiting draws and before read-ahead.
        const bool goes_on = AsyncPipelines() && !LegacyWaits() && !WritesMemory(S().infos) &&
                             !NeverSkipped(S().infos) && !MenusWait();
        auto* const queued_states = liverpool->PipeReadAheadStates();
        if (queued_states) {
            queued_states->NoteMiss();
        }
        if (pending != pending_builds.end()) {
            build = pending->second;
            pending_builds.erase(pending);
            predicted = true;
            // PERF-031: the read-ahead reads the command thread's state; not with the draw pipe.
            if (Common::PerfFeatureEnabled(19) && !liverpool->Pipelined() &&
                draws_since_scan >= last_scan_draws) {
                // Past the last read-ahead: keep reading from where it stopped.
                const auto key = S().graphics_key;
                ReadAhead(params);
                ASSERT_MSG(S().graphics_key == key, "Read-ahead changed the current pipeline key");
            }
        } else if (Common::PerfFeatureEnabled(19) && !liverpool->Pipelined()) {
            const auto key = S().graphics_key;
            build = StartPipelineBuild(true, goes_on);
            ReadAhead(params);
            ASSERT_MSG(S().graphics_key == key, "Read-ahead changed the current pipeline key");
        } else if (queued_states) {
            // PERF-034: a worker builds it while this thread starts the builds the command
            // thread's read-ahead queues meanwhile.
            build = StartPipelineBuild(true, goes_on);
        } else {
            // Queue even when read-ahead/draw-pipe helpers are disabled. Retain the job
            // in pending_builds below so a later draw installs its completed pipeline.
            build = StartPipelineBuild(true, goes_on);
        }
        // PERF-076: a draw does not wait for a new pipeline. Its build goes on on a worker, the
        // draws that need it are skipped until it is done (a frame or two of a missing object),
        // and the game does not stall for the 60-140 ms a build takes. SHADGT_ASYNC_PIPELINES=0
        // or -DisablePerf 76 waits as before.
        // PERF-103: in slow-motion mode every new pipeline goes on in the background at once
        // and the game goes on in slow motion until it is built.
        // D10: a pipeline of old translations is built right away (the driver usually has it
        // from the old renderer's sessions, so it takes milliseconds).
        if (build && AsyncPipelines() && !LegacyWaits() && !WritesMemory(S().infos) &&
            !NeverSkipped(S().infos) && !MenusWait() &&
            [&] {
                if (!CacheHas(S().graphics_key)) { // PERF-GT7-806
                    return build->done.wait_for(QuickWait());
                }
                const auto start = std::chrono::steady_clock::now();
                const auto status = build->done.wait_for(ReleasedRebuildWait());
                const auto took = std::chrono::steady_clock::now() - start;
                NoteRebuildWaited(took); // PERF-GT7-807
                NoteStoredWait(took, status == std::future_status::ready); // PERF-GT7-810
                return status;
            }() != std::future_status::ready) {
            build->async = true;
            pending_builds[S().graphics_key] = build;
            graphics_pipelines.erase(it);
#ifndef NDEBUG
            ++async_stats.deferred;
#endif
#ifndef NDEBUG
            ++async_stats.skipped_draws;
#endif
            NoteSkippedDraw(); // PERF-103
            NoteAsyncSkip(build, false);
#ifdef RYTY_GPU
            PromoteHudBuild(build); // FIX-SGT-279
#endif
            if (wait_for_shaders && OneOffBounded()) {
                skipped_build = build; // FIX-GTS-517: waited for with a deadline
            }
            return nullptr;
        }
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-356: diagnostics builds only
        // DIAG-GTS-515: out of races, why this draw waits for its pipeline, and how long.
        MenuWaitTally menu_wait_tally{!RaceNeverWaits(), WaitReason(), pipeline_hash, Regs()};
#endif
        if (build) {
            // A read-ahead job becomes urgent once this draw actually needs it.
            // Requeue the shared build at the front rather than waiting behind
            // unrelated cosmetic jobs. FinishBuild's atomic claim permits only
            // one worker to compile it; the old queued closure becomes a no-op.
            if (!build->urgent && !build->started.load(std::memory_order_acquire) &&
                build->done.wait_for(std::chrono::microseconds{0}) != std::future_status::ready) {
                build->urgent = true;
                QueueBuild(build, BuildQueue::Kind::Urgent);
            }
            if (t_required_lookup_lock &&
                CanUnlockRequired(regs_override != nullptr, force_legacy, fallback_nested,
                                  defer_misses) && PreservesDepthOutput() &&
                build->done.wait_for(std::chrono::microseconds{0}) != std::future_status::ready) {
                // Keep the job discoverable while the recorder sleeps. Do not retain an
                // iterator or draw-stage pointers across the unlock: another lookup can
                // install the result or rehash the maps. Recompute the key on return.
                pending_builds[S().graphics_key] = build;
                graphics_pipelines.erase(it);
                auto* lock = std::exchange(t_required_lookup_lock, nullptr);
                ++build->required_waiters;
                SCOPE_EXIT { --build->required_waiters; };
                WaitOutsideLookup(*lock, unlocked_required_waits, [&] {
                    Common::GuestClock::CompilePause pause{Common::GuestClock::HoldSite::RequiredBuild};
                    Common::SetCompileCoresWide(true);
                    SCOPE_EXIT { Common::SetCompileCoresWide(false); };
                    while (build->done.wait_for(std::chrono::milliseconds{5}) !=
                           std::future_status::ready) {
                        if (RetryBlockedReadAhead() && lock->try_lock()) {
                            SCOPE_EXIT { lock->unlock(); };
                            const auto* previous_required = t_required_pipeline_build;
                            t_required_pipeline_build = &build->done;
                            SCOPE_EXIT { t_required_pipeline_build = previous_required; };
                            BuildQueuedStates(params, false);
                        }
                    }
                });
                return GetGraphicsPipeline(params);
            }
#ifndef NDEBUG
            const auto wait_start = std::chrono::steady_clock::now();
            if (GeometryTrace::current) GeometryTrace::Record("wait_begin", GeometryTrace::current, pipeline_hash);
#endif
            // Queueing a cosmetic job must not freeze input/audio clocks. Hold
            // them only while this command actually needs an unfinished build.
            std::optional<Common::GuestClock::CompilePause> hold;
            const bool widen_compile = build->done.wait_for(std::chrono::microseconds{0}) !=
                                       std::future_status::ready;
            if (widen_compile) {
                hold.emplace(Common::GuestClock::HoldSite::BuildWait);
                Common::SetCompileCoresWide(true);
            }
            SCOPE_EXIT { if (widen_compile) Common::SetCompileCoresWide(false); };
            if (queued_states) {
                Common::Nvtx::Scope nvtx{"wait for pipeline build"}; // DIAG-056
                WaitForBuild(*build, params);
            }
            // Only compiler workers claim and execute builds. Required draws can wait for
            // completion, but never run the compiler on the GPU command/recorder thread.
            build->done.get();
            hold.reset();
#ifndef NDEBUG
            const auto now = std::chrono::steady_clock::now();
            if (GeometryTrace::current) {
                GeometryTrace::Record("wait_end", GeometryTrace::current, pipeline_hash);
                if (now - wait_start >= std::chrono::milliseconds{50}) GeometryTrace::Trigger();
            }
            if (queued_states) {
                ++queued_state_stats.waits;
                queued_state_stats.wait_ms +=
                    std::chrono::duration<double, std::milli>(now - wait_start).count();
            }
            ++Common::GetWorkCounters().pipeline_waits;
            Common::GetWorkCounters().pipeline_wait_us += u64(
                std::chrono::duration_cast<std::chrono::microseconds>(now - wait_start).count());
            RyDiag::RecordElapsed(RyDiag::Zone::PipelineWait, now - wait_start, pipeline_hash);
            // DIAG-124: why this draw waited instead of being skipped.
            std::string why;
            if (!AsyncPipelines()) why += " no-async";
            if (S().key_uses_legacy) why += " legacy";
            if (WritesMemory(S().infos)) why += " writes-memory";
            if (NeverSkipped(S().infos)) why += " required-output";
            if (MenusWait()) why += " menus";
            LOG_WARNING(Render_Vulkan,
                        "Pipeline {:#x} {}: built {:.1f} ms after it was queued, draw waited "
                        "{:.1f} ms (DIAG-124:{})",
                        pipeline_hash, predicted ? "read ahead" : "on demand",
                        std::chrono::duration<double, std::milli>(now - build->queued).count(),
                        std::chrono::duration<double, std::milli>(now - wait_start).count(),
                        why.empty() ? " ready within the quick wait" : why);
#endif
            build->pipeline->SetStageInfos(S().infos);
            sdata = build->sdata;
            it.value() = std::move(build->pipeline);
        }

        if (!S().key_uses_legacy) { // D10: old translations are not in this store
            RegisterPipelineData(S().graphics_key, pipeline_hash, sdata);
            PipelineUses::NoteUse(pipeline_hash); // FIX-SGT-192
        } else {
#ifndef NDEBUG
            ++legacy_stats.pipelines;
#endif
        }
        ++num_new_pipelines;
        MaybeSaveDriverCache();

        if (EmulatorSettings.IsShaderCollect()) {
            for (auto stage = 0; stage < MaxShaderStages; ++stage) {
                if (S().infos[stage]) {
                    auto& m = S().modules[stage];
                    module_related_pipelines[m].emplace_back(S().graphics_key);
                }
            }
        }
    } else if (!prewarm_unclaimed.empty()) {
        // FIX-GTS-468: a stored pipeline adopted before its first draw; stored again, so the
        // next session builds it among the first (as the PERF-038 install above does).
        if (const auto unclaimed = prewarm_unclaimed.find(S().graphics_key);
            unclaimed != prewarm_unclaimed.end()) {
            auto sdata = std::move(unclaimed.value().sdata);
            prewarm_unclaimed.erase(unclaimed);
            if (!S().key_uses_legacy) {
                const u64 hash = std::hash<GraphicsPipelineKey>{}(S().graphics_key);
                RegisterPipelineData(S().graphics_key, hash, sdata);
                PipelineUses::NoteUse(hash); // FIX-SGT-192
            }
        }
    }
    if (is_new) retention_now = std::chrono::steady_clock::now();
    pipeline_last_use[it->second.get()] = retention_now;
    return it->second.get();
}

// PERF-SGT-507 (SHADGT_COMPUTE_WAIT_UNLOCKED=0: off): out of a race the recorder waits for a new compute pipeline, for later draws
// may read what it writes. It held the lookup lock all the while, which the command thread needs to start any other build: a new
// scene stood still with one to three shaders being compiled, and the few hundred of its draws were only started after that.
const ComputePipeline* PipelineCache::GetComputePipelineUnlocked() {
    static const bool enabled = [] {
        const char* env = std::getenv("SHADGT_COMPUTE_WAIT_UNLOCKED");
        return !(env && env[0] == '0');
    }();
    if (!enabled) {
        return GetComputePipeline();
    }
    // As the command thread's selection (PERF-GTS-501): a build is started, not waited for. While a capture runs it
    // is waited for in there, as before.
    const ComputePipeline* const pipeline = GetComputePipeline(true);
    if (pipeline || !TakeComputeDeferred()) {
        return pipeline;
    }
    const ComputePipelineKey key = compute_key; // the command thread's look-ups change it meanwhile
    std::unique_lock lock{lookup_mutex, std::adopt_lock};
    SCOPE_EXIT {
        lock.release(); // the caller's
    };
    {
        const Common::GuestClock::CompilePause pause{Common::GuestClock::HoldSite::Compute};
        // Looked up anew each time: the command thread may have taken it, or moved the table.
        const auto building = [&] {
            const auto it = pending_computes.find(key);
            return it != pending_computes.end() &&
                   it->second.done.wait_for(std::chrono::seconds{0}) != std::future_status::ready;
        };
        while (building()) {
            WaitOutsideLookup(lock, unlocked_required_waits, [] { std::this_thread::sleep_for(std::chrono::milliseconds{1}); });
        }
    }
    return GetComputePipeline();
}

const ComputePipeline* PipelineCache::GetComputePipeline(bool select_ahead) {
    fallback_miss = false;
    compute_deferred = false;
    bool key_valid = RefreshComputeKey();
    if (!key_valid && fallback_miss) {
        // D10: as for graphics, the old translation while the new one is made.
        fallback_nested = true;
        force_legacy = true;
        key_valid = RefreshComputeKey() && !S().legacy_failed;
        force_legacy = false;
#ifndef NDEBUG
        ++(key_valid ? legacy_stats.fallback_ok : legacy_stats.fallback_none);
#endif
        if (!key_valid) {
            key_valid = RefreshComputeKey();
        }
        fallback_nested = false;
    }
    if (!key_valid) {
        return nullptr;
    }
    // PERF-GTS-493: in a race a dispatch whose pipeline is still building is skipped; out of a
    // race it waits for it below, as before.
    auto pending = pending_computes.find(compute_key);
    const bool race_skips = RaceNeverWaits() && !MenusWait(); // not while a capture runs
    // PERF-GTS-501: out of a race the command thread's selection does not wait for a compute
    // pipeline either: it starts the build and goes on (selecting the next draws and starting
    // their builds meanwhile); the recorder looks the pipeline up again at the dispatch and waits
    // for it there. A cold GT7 menu waited 58 times for compute pipelines on the command thread,
    // 11.5 s, each a different pipeline built one after the other (RTX 4070 only).
    // SHADGT_COMPUTE_SELECT_WAITS=1: the selection waits as before.
    static const bool select_defers = [] {
        const char* env = std::getenv("SHADGT_COMPUTE_SELECT_WAITS");
        return !(env && env[0] == '1');
    }();
    const bool defers = select_ahead && select_defers && !race_skips && !MenusWait();
    if (pending != pending_computes.end() && (race_skips || defers) &&
        pending->second.done.wait_for(std::chrono::seconds{0}) != std::future_status::ready) {
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-356: read by PERF-GTS-493's lines only
        if (race_skips) ++pending.value().skipped;
#endif
        compute_deferred = defers;
        return nullptr;
    }
    const auto [it, is_new] = compute_pipelines.try_emplace(compute_key);
    if (is_new) {
        std::optional<Common::GuestClock::CompilePause> hold; // FIX-044, while it is waited for
        const auto pipeline_hash = std::hash<ComputePipelineKey>{}(compute_key);
        if (pending == pending_computes.end()) {
            LOG_INFO(Render_Vulkan, "Compiling compute pipeline {:#x}", pipeline_hash);
        }

        ComputePipeline::SerializationSupport sdata{};
        RYDIAG_SCOPE(PipelineBuild, pipeline_hash);
        // Out of a race a compute dispatch is not dropped: later draws may consume its writes,
        // so the pipeline is published before the dispatch is recorded (in a race,
        // PERF-GTS-493 skips it until a worker has built it). The shader inputs are owned by
        // the worker's job; it is never handed mutable command-thread state.
        struct ComputeBuild {
            Shader::Info info;
            std::vector<u32> user_data;
            ComputePipeline::SerializationSupport sdata{};
            std::chrono::steady_clock::time_point built{}; ///< PERF-GTS-493: when the worker ended
        };
        // FIX-GT7-150: how long this build took, from its queueing to the worker's end (the
        // recipe check below; for one built in the background, not the frames skipped after).
        std::chrono::steady_clock::time_point build_start;
        std::future<std::unique_ptr<ComputePipeline>> completion;
        std::function<ComputePipeline::SerializationSupport()> take_sdata;
        std::function<std::chrono::steady_clock::time_point()> take_built;
        if (pending != pending_computes.end()) {
            // PERF-GTS-493: built in the background while its dispatches were skipped.
            build_start = pending->second.start;
            completion = std::move(pending.value().done);
            take_sdata = std::move(pending.value().sdata);
            take_built = std::move(pending.value().built);
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-356: diagnostics builds only
            const u64 skipped = pending->second.skipped;
#endif
            pending_computes.erase(pending);
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-356: diagnostics builds only
            static std::atomic<u32> logged{};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 200) {
                const auto now = std::chrono::steady_clock::now();
                const auto built = completion.wait_for(std::chrono::seconds{0}) ==
                                           std::future_status::ready
                                       ? take_built()
                                       : now;
                LOG_WARNING(Render_Vulkan,
                            "PERF-GTS-493: compute pipeline {:#x} built by a worker {:.0f} ms "
                            "after it was queued, installed {:.0f} ms after; {} dispatches "
                            "skipped meanwhile",
                            pipeline_hash,
                            std::chrono::duration<double, std::milli>(built - build_start).count(),
                            std::chrono::duration<double, std::milli>(now - build_start).count(),
                            skipped);
            }
#endif
        } else {
            ++Common::GetWorkCounters().pipelines_compiled;
            build_start = std::chrono::steady_clock::now();
            auto inputs = std::make_shared<ComputeBuild>();
            inputs->info = *S().infos[0];
            inputs->user_data.assign(inputs->info.user_data.begin(), inputs->info.user_data.end());
            inputs->info.user_data = inputs->user_data;
            const auto key = compute_key;
            const auto module = S().modules[0];
            // FIX-SGT-411: a compute shader the store lacked shows the compile notice while built.
            auto new_shader = std::make_shared<NewShaderWork>();
            if (inputs->info.new_this_session) new_shader->Take();
            auto job = std::make_shared<std::packaged_task<std::unique_ptr<ComputePipeline>()>>(
                [this, inputs, key, module, new_shader] {
                    SCOPE_EXIT { new_shader->Release(); };
                    const bool foreground = ForegroundCompileOn(); // PERF-GT7-032 (port)
                    if (foreground) Common::BeginForegroundCompile();
                    SCOPE_EXIT { if (foreground) Common::EndForegroundCompile(); };
                    auto made = std::make_unique<ComputePipeline>(instance, scheduler, desc_heap,
                        profile, *pipeline_cache, key, inputs->info, module, inputs->sdata);
                    inputs->built = std::chrono::steady_clock::now();
                    return made;
                });
            completion = job->get_future();
            take_sdata = [inputs] { return inputs->sdata; };
            take_built = [inputs] { return inputs->built; };
            if (!build_workers) build_workers = std::make_unique<PipelineBuildWorkers>();
            build_workers->Push([job] { (*job)(); }, BuildQueue::Kind::Urgent);
            if ((race_skips || defers) &&
                completion.wait_for(std::chrono::seconds{0}) != std::future_status::ready) {
                // PERF-GTS-493: in a race this dispatch and the next ones with this pipeline are
                // skipped until a worker has built it. PERF-GTS-501: out of one, the selection
                // goes on and the recorder waits for it at the dispatch.
                pending_computes.emplace(compute_key,
                                         PendingCompute{std::move(completion), std::move(take_sdata),
                                                        std::move(take_built), build_start,
                                                        race_skips ? 1u : 0u});
                compute_pipelines.erase(it);
                compute_deferred = defers;
                return nullptr;
            }
        }
        if (completion.wait_for(std::chrono::seconds{0}) != std::future_status::ready) {
            hold.emplace(Common::GuestClock::HoldSite::Compute);
        }
        it.value() = completion.get();
        hold.reset();
        it.value()->SetStageInfo(*S().infos[0]);
        const double ms =
            std::chrono::duration<double, std::milli>(take_built() - build_start).count();
        if (const Shader::Info* info = S().infos[0]; WarmComputeOn() && info) {
            const auto dir = WarmComputeDir();
            const auto file = dir / fmt::format("{:#018x}-{:#018x}.bin", pipeline_hash,
                                                  ComputePipeline::RecipePolicy(instance, profile));
            std::error_code ec;
            // FIX-GT7-150 (SHADGT_WARM_COMPUTE_REFRESH=0: as before): a recipe was written once and
            // never again, so once a renderer update changed a program's translation the warm-up
            // went on building the old code at every start while the pipeline of the new code was
            // built here, the game waiting: on a PC whose recipes were five days old, the same 16
            // of 335 were built here in every session the driver lacked them (60 ms to 1.6 s
            // each, 8-10 s in all; the SPIR-V of all 16 differed from their recipe's). A build
            // that took long although its recipe was there has a recipe that did not serve: it is
            // compared with this pipeline's code and written again when different (a recipe the
            // warm-up had not reached yet is the same, and left alone).
            static const bool refresh = [] {
                // GT7 by default; GT Sport keeps its recipes as written (PERF-260) unless =1.
                const char* env = std::getenv("SHADGT_WARM_COMPUTE_REFRESH");
                return env && *env ? env[0] != '0' : Common::IsGt7();
            }();
            const bool known = std::filesystem::exists(file, ec);
            if (!known || (refresh && ms >= 50.0)) {
                std::optional<size_t> perm;
                if (const auto prog = program_cache.find(info->pgm_hash); prog != program_cache.end()) {
                    const auto& modules = prog->second->modules;
                    for (size_t i = 0; i < modules.size(); ++i)
                        if (modules[i].module == S().modules[0]) { perm = i; break; }
                }
                std::vector<u32> spirv;
                if (perm) Storage::DataBase::Instance().Load(Storage::BlobType::ShaderBinary,
                    fmt::format("{:#018x}_{}", info->pgm_hash, *perm), spirv);
                std::filesystem::create_directories(dir, ec);
                if (IsCompleteSpirv(spirv) && it.value()->SaveRecipe(file, spirv) && known) {
                    LOG_INFO(Render_Vulkan,
                             "FIX-GT7-150: compute pipeline {:#x} took {:.0f} ms although its "
                             "recipe was there; the recipe held other code and is written again",
                             pipeline_hash, ms);
                }
            }
        }
        sdata = take_sdata();
        if (!S().key_uses_legacy) { // D10
            RegisterPipelineData(compute_key, sdata);
        }
        ++num_new_pipelines;
        MaybeSaveDriverCache();

        if (EmulatorSettings.IsShaderCollect()) {
            auto& m = S().modules[0];
            module_related_pipelines[m].emplace_back(compute_key);
        }
    }
    if (is_new) retention_now = std::chrono::steady_clock::now();
    pipeline_last_use[it->second.get()] = retention_now;
    return it->second.get();
}

} // namespace Vulkan
