// REFACTOR-SGT-308: PipelineCache's waits, read-ahead and queued builds, moved from vk_pipeline_cache.cpp.
#include "video_core/renderer_vulkan/vk_pipeline_cache_internal.h"

namespace Vulkan {


bool PipelineCache::LegacyWaits() const {
    // Keep going: rendering must not wait for a cosmetic pipeline.
    if (CompileMode() == 2) return false;
    // FIX-119: a pipeline of the old renderer's translations (D10) is built at once, as the
    // driver usually has it already. Not in a race: there one the driver did not have stopped
    // the game for up to seconds (19.7 s of such waits in one test race); it builds in the
    // background like the rest. -DisablePerf 141 waits for them in races too.
    if (!S().key_uses_legacy) {
        return false;
    }
#ifdef RYTY_GPU
    static const bool skip_in_races = Common::PerfFeatureEnabled(141);
    if (skip_in_races && RytyGtsInRace()) {
        return false;
    }
#endif
    return true;
}

std::chrono::microseconds PipelineCache::QuickWait() {
    // FIX-GTS-522: keep going (compile mode 2) and races skipped every draw whose pipeline was not
    // built yet, even one the driver had cached: 1,434 of 1,476 GT7 builds in a race took under
    // 2 ms and each of their draws still popped in a frame later. Their draws now wait a little:
    // per 16 ms window SHADGT_QUICK_WAIT_US in all (4000; 2000 in a race), half of it per draw at
    // most. 0: no wait in keep-going mode or races, as before.
    static const std::chrono::microseconds keep_going_budget = [] {
        const char* env = std::getenv("SHADGT_QUICK_WAIT_US");
        return std::chrono::microseconds{env && *env ? std::max(0ll, std::strtoll(env, nullptr, 10))
                                                     : 4000ll};
    }();
    std::chrono::microseconds window_budget{4000};
    bool limited = false;
    if (CompileMode() == 2) {
        if (keep_going_budget.count() == 0) return std::chrono::microseconds{0};
        window_budget = keep_going_budget;
        limited = true;
    }
#ifdef RYTY_GPU
    if (RytyGtsInRace()) {
        if (keep_going_budget.count() == 0) return std::chrono::microseconds{0};
        window_budget = keep_going_budget / 2;
        limited = true;
    }
#endif
    if (limited) {
        using namespace std::chrono;
        static thread_local steady_clock::time_point window{};
        static thread_local microseconds used{};
        const auto now = steady_clock::now();
        if (now - window > milliseconds{16}) {
            window = now;
            used = microseconds{0};
        }
        const auto wait = std::clamp(window_budget - used, microseconds{0}, window_budget / 2);
        used += wait;
        return wait;
    }
    // FIX-114: a draw whose new pipeline is building waits for it a little, so the pipelines
    // that build quickly (the driver had them, or small ones) are drawn at once and only the
    // slow ones pop in a moment later. At most 4 ms of waiting in any 16 ms, 2 ms per draw.
    // -DisablePerf 137 skips without waiting.
    static const bool enabled = Common::PerfFeatureEnabled(137);
    if (!enabled) {
        return std::chrono::microseconds{0};
    }
    using namespace std::chrono;
    static thread_local steady_clock::time_point window{};
    static thread_local microseconds used{};
    const auto now = steady_clock::now();
    if (now - window > milliseconds{16}) {
        window = now;
        used = microseconds{0};
    }
    const auto wait = std::clamp(microseconds{4000} - used, microseconds{0}, microseconds{2000});
    used += wait; // charged up front: simple, and errs on the side of fewer waits
    return wait;
}

// PERF-GT7-807: what a thread has waited for rebuilds in its 16 ms window: the time really waited.
// It was charged up front (3 ms a draw of 6), so two draws a window waited and the others were left
// out, though a load from the driver's cache takes 0.7 ms.
namespace {
struct RebuildWaited {
    std::chrono::steady_clock::time_point window{};
    std::chrono::microseconds used{};
};
thread_local RebuildWaited t_rebuild_waited;
} // namespace

void PipelineCache::NoteRebuildWaited(std::chrono::steady_clock::duration waited) {
    t_rebuild_waited.used += std::chrono::duration_cast<std::chrono::microseconds>(waited);
}

std::chrono::microseconds PipelineCache::ReleasedRebuildWait() {
    // FIX-SGT-036: in a race, a draw whose pipeline was released (GT Sport's precompile keeps
    // 1024 of ~8000) waits for its rebuild a little longer than for a new pipeline: almost all
    // are driver-cache hits of a millisecond or two (1565 of 1582 at Alsace), and with the race's
    // quick wait (1 ms a draw, 2 ms per 16 ms) many still missed it and popped in a frame late.
    // SHADGT_RACE_REBUILD_WAIT_US a draw at most (3000), twice that per 16 ms window; a slower
    // rebuild is skipped until it is built.
    static const std::chrono::microseconds per_draw = [] {
        const char* env = std::getenv("SHADGT_RACE_REBUILD_WAIT_US");
        return std::chrono::microseconds{
            env && *env ? std::max(0ll, std::strtoll(env, nullptr, 10)) : 3000ll};
    }();
    using namespace std::chrono;
    auto& [window, used] = t_rebuild_waited;
    const auto now = steady_clock::now();
    if (now - window > milliseconds{16}) {
        window = now;
        used = microseconds{0};
    }
    return std::clamp(per_draw * 2 - used, microseconds{0}, per_draw); // PERF-GT7-807: NoteRebuildWaited
}

bool PipelineCache::MenusWait() {
    // Captures retain every producer, including intermediate lighting passes,
    // until their actual save job completes. Ordinary Keep Going menu frames
    // may skip cosmetic work; an unavailable/ambiguous capture hook fails closed.
#ifdef RYTY_GPU
    static const bool logged = [] {
        LOG_INFO(Render_Vulkan, "Compile policy: mode={} (0=pause, 1=slow motion, 2=keep going), capture guard idle={}, "
                 "GT Sport project hooks={}",
                 CompileMode(), RytyGtsMenuCaptureCanContinue(), RytyGtsProjectHooks());
        return true;
    }();
    (void)logged;
    const bool photo = RytyGtsPhotoCaptureRunning(); // FIX-SGT-049
#ifdef SHADGT_DIAGNOSTICS
    // A line where a photo starts and where it ends, among the waits it causes (DIAG-GTS-515
    // counts them as "capture or menu policy").
    static std::atomic<bool> photo_was{false};
    if (photo_was.load(std::memory_order_relaxed) != photo &&
        photo_was.exchange(photo, std::memory_order_relaxed) != photo) {
        LOG_WARNING(Render_Vulkan, "FIX-SGT-049: GT Sport photo capture {}: {}", photo ? "begins" : "ends",
                    photo ? "every draw and dispatch waits for its pipeline" : "menus as before");
    }
#endif
    // FIX-GT7-140: without GT Sport's project hook (GT7) shadgt7's rule applies, see the policy.
    return Native::MenuCompileMustWait(CompileMode(), RytyGtsInRace(),
                                       RytyGtsMenuCaptureAvailable(), RytyGtsMenuCaptureCanContinue(),
                                       RytyGtsProjectHooks(), photo);
#else
    return false;
#endif
}

bool PipelineCache::RaceNeverWaits() {
#ifdef RYTY_GPU
    // PERF-GTS-493: a cold race (no shader translated, nothing in the driver's cache) stopped
    // for the draws and dispatches that still waited for their pipeline: one-off pictures
    // (FIX-198, FIX-GT7-121/135/153), GT7's one-shot list, learned one-off kinds, and every
    // compute dispatch (built one by one, the game waiting: 472 waits, 160 s over eight cold GT7
    // sessions, RTX 4070 only), up to frames of 80 s at a race load. While a race runs (see
    // below) they are now skipped like every other draw until their build is done, and a
    // compute dispatch until its pipeline is built on a worker: the game never stops for a
    // pipeline. The price: a picture the game draws only once, or a dispatch it runs only once,
    // may stay missing for the race (the end-of-race report lists them, see ReportRaceMissing).
    // Still waited for: draws that write memory (PERF-076, none measured in those sessions),
    // the translation of a compute shader or of a draw that may not be skipped
    // (SkipTranslationWait), and a capture in progress (MenusWait). Both games: the race flag is
    // GT Sport's race projects and GT7's org_race gate (GAME-002). SHADGT_RACE_NEVER_WAITS=0:
    // as before.
    // With GAME-006's race state, only from the start countdown on: the loading and the pre-race
    // screen wait for these as before (a picture or a dispatch made only there, such as GT
    // Sport's 16384x16384 circuit shadow map, was otherwise lost for the whole race; the user's
    // rule: waits are allowed before the 3-2-1, never after it). Without the hook: the whole
    // race session.
    // FIX-SGT-006: once a race session has reached its countdown, it stays "running" until the
    // session ends. GAME-006 reads "not running" at a time trial's lap line too (finish), and
    // there the ghost that appears after a lap waited for its new pipelines: GT Sport held its
    // clocks 257 and 299 ms at that moment (FIX-044, fragment libraries of 310-360 ms). Only the
    // loading and pre-race screen before the session's first countdown wait now.
    // SHADGT_RACE_WAITS_AFTER_FINISH=1: waits come back at each finish, as before.
    static const bool enabled = [] {
        const char* env = std::getenv("SHADGT_RACE_NEVER_WAITS");
        return !(env && env[0] == '0');
    }();
    static const bool waits_after_finish = [] {
        const char* env = std::getenv("SHADGT_RACE_WAITS_AFTER_FINISH");
        return env && env[0] == '1';
    }();
    static std::atomic<bool> session_started{false};
    if (!RytyGtsInRace()) {
        session_started.store(false, std::memory_order_relaxed);
        return false;
    }
    const bool running = RytyRaceRunning();
    if (running) session_started.store(true, std::memory_order_relaxed);
    const bool started =
        running || (!waits_after_finish && session_started.load(std::memory_order_relaxed));
    return enabled && AsyncPipelines() && (started || !RytyRaceStartSignal());
#else
    return false;
#endif
}

void PipelineCache::ReportRaceMissing(std::chrono::steady_clock::time_point now) {
#if defined(RYTY_GPU) && defined(SHADGT_DIAGNOSTICS) // PERF-SGT-356: diagnostics builds only
    // PERF-GTS-493: the end-of-race report of the compute side (the lookup lock is held): the
    // dispatches skipped while their pipeline built, and the pipelines whose dispatch never
    // came back once built (a dispatch the game runs only once: lost for this race). Written
    // when the race stops running or the race session ends, and every 60 s in a race.
    const bool in_race = RytyGtsInRace();
    const bool running = RytyRaceRunning();
    const bool session_ended = race_report.in_race && !in_race;
    const bool ended = session_ended || (race_report.running && !running);
    const bool periodic = in_race && !pending_computes.empty() &&
                          now - race_report.last >= std::chrono::seconds{60};
    race_report.in_race = in_race;
    race_report.running = running;
    if ((!ended && !periodic) || pending_computes.empty()) return; // nothing missing: no line
    race_report.last = now;
    u32 building = 0, never_installed = 0;
    u64 skipped = 0;
    std::string list;
    for (const auto& [key, entry] : pending_computes) {
        const bool built = entry.done.wait_for(std::chrono::seconds{0}) ==
                           std::future_status::ready;
        (built ? never_installed : building) += 1;
        skipped += entry.skipped;
        if (list.size() < 1200) {
            list += fmt::format(" {:#x} ({}, {} skipped, {:.0f} s ago);",
                                std::hash<ComputePipelineKey>{}(key),
                                built ? "built, its dispatch never came back" : "building",
                                entry.skipped,
                                std::chrono::duration<double>(now - entry.start).count());
        }
    }
    LOG_WARNING(Render_Vulkan,
                "PERF-GTS-493 {}: compute pipelines not installed: {} built whose dispatch never "
                "came back, {} still building; {} dispatches skipped for them{}{}",
                session_ended ? "end of the race session"
                : ended       ? "race stopped (pause, retry or finish)"
                              : "race report (60 s)",
                never_installed, building, skipped,
                list.empty() ? "" : ":", list);
#else
    (void)now;
#endif
}

bool PipelineCache::CancelBuild(PipelineBuild& build) {
    // A worker may already have taken the job and wait in FinishBuild for whoever claimed the
    // build; release it, the build stays empty.
    return CanCancelRequiredBuild(build.required_waiters) && CancelUnstartedPipeline(build);
}

void PipelineCache::QueueBackgroundBuild(const std::shared_ptr<PipelineBuild>& build) {
    if (!build_workers) {
        build_workers = std::make_unique<PipelineBuildWorkers>();
    }
    build_workers->PushBackground([this, build] {
        if (!build->started.load()) {
            FinishBuild(*build);
#ifndef NDEBUG
            ++prewarm_built;
#endif
        }
        if (build->preloading) { // FIX-GTS-468: AdoptPrewarmed takes it from pending_builds
            try {
                std::scoped_lock lk{prewarm_finished_mutex};
                prewarm_finished.push_back(build);
                prewarm_finished_any.store(true, std::memory_order_release);
            } catch (const std::bad_alloc&) {
                // Not adopted: it stays in pending_builds as before this fix.
            }
        }
        ++g_precompile_done; // PERF-098
    }, QueueTessellatedHeavy(*build));
}

// PERF-SGT-271: whether a queued build takes one of the queue's heavy slots
// (CompilerWorkerBudget::HeavyQueueLimit). With SHADGT_TESS_BUILDS above 1 every tessellated
// build does, as HeavyBuildGate admits that many at its driver call: a worker no longer takes a
// fifth one only to wait there (a cold GT7 precompile logged 400+ waits of 1-3 s, GT7 using
// about 10 of 16 logical processors). SHADGT_TESS_BUILDS=1 keeps the single slot as before.
bool PipelineCache::QueueTessellatedHeavy(const PipelineBuild& build) const {
    if (!Common::PerfFeatureEnabled(79)) {
        return false;
    }
    const bool tessellated = build.infos[u32(Shader::SwStage::TessellationControl)] != nullptr;
    if (TessBuildsAsked() > 1) {
        return tessellated;
    }
    return QueueWholeTessellation(tessellated, build.preloading, PrecompileHoldsGame(),
        SharedPipelineLibrariesEnabled(instance.IsGraphicsPipelineLibrarySupported(),
                                       instance.IsWholePrewarm(), build.preloading));
}

void PipelineCache::ReadAheadAtBufferStart() {
    using namespace std::chrono_literals;
    if (!build_workers || !Common::PerfFeatureEnabled(20) || !Common::PerfFeatureEnabled(19) ||
        std::chrono::steady_clock::now() - last_pipeline_miss > 2s) {
        return;
    }
    // No draw is being processed, so nothing needs restoring afterwards.
    ReadAhead(S().draw_indirect_params, false);
}

void PipelineCache::ReadAhead(const DrawIndirectParams params, bool restore) {
#ifndef NDEBUG
    const auto start = std::chrono::steady_clock::now();
#endif
    u32 draws = 0;
    u32 started = 0;
    u32 evaluated = 0;
    const bool dedupe = Common::PerfFeatureEnabled(21);
    liverpool->ScanAheadForPipelines([&](const AmdGpu::Regs& regs) {
        ++draws;
        // FIX-014: draws the rasterizer filters out (Rasterizer::FilterDraw) never get a
        // pipeline; building one for them can fail (primitive type 'None' asserted on a build
        // worker when selecting a car).
        using OperationMode = AmdGpu::ColorControl::OperationMode;
        const auto mode = regs.color_control.mode;
        if (regs.primitive_type == AmdGpu::PrimitiveType::None ||
            mode == OperationMode::EliminateFastClear || mode == OperationMode::FmaskDecompress ||
            mode == OperationMode::Resolve) {
            return false;
        }
        if (dedupe) {
            // Everything the pipeline key is built from that the commands can change: graphics
            // shader registers (programs and user data), context registers (targets, blending,
            // depth, rasterizer state) and the primitive type.
            const auto& r = regs.reg_array;
            constexpr u32 ShGfxRegs = 0x200;
            constexpr u32 NumContextRegs = 0x400;
            constexpr u32 PrimitiveRegs = 0x100;
            std::array<u32, ShGfxRegs> sh;
            std::memcpy(sh.data(), &r[AmdGpu::Regs::ShRegWordOffset], sizeof(sh));
            if (Common::PerfFeatureEnabled(22)) {
                // PERF-022: user data (per-draw constants and resource pointers) changes on
                // nearly every draw; the programs and the other state decide the pipeline.
                // Each stage's 16 user data registers start 0xC after its program registers.
                for (u32 stage_base = 0; stage_base < ShGfxRegs; stage_base += 0x40) {
                    std::fill_n(sh.begin() + stage_base + 0xC, 16, 0u);
                }
            }
            u64 hash = XXH3_64bits(sh.data(), sizeof(sh));
            hash = XXH3_64bits_withSeed(&r[AmdGpu::Regs::ContextRegWordOffset],
                                        NumContextRegs * sizeof(u32), hash);
            hash = XXH3_64bits_withSeed(&r[AmdGpu::Regs::UconfigRegWordOffset + 0x200],
                                        PrimitiveRegs * sizeof(u32), hash);
            if (!read_ahead_states.insert(hash).second) {
                return false;
            }
            if (read_ahead_states.size() > 1u << 16) {
                read_ahead_states.clear();
            }
        }
        ++evaluated;
        S().draw_indirect_params = {};
        const bool valid = TrySpeculativeKey(regs_override, &regs, [&] { return RefreshGraphicsKey(); });
        if (!valid || !HasSupportedColorTargets() || graphics_pipelines.contains(S().graphics_key)) {
            return false;
        }
        if (pending_builds.contains(S().graphics_key)) {
            return false;
        }
        pending_builds.emplace(S().graphics_key, StartPipelineBuild(false));
#ifndef NDEBUG
        if (auto* trace = KeyTrace()) trace->Ahead(S().graphics_key, KeyTracePrograms(S().infos),
                                                   S().draw_indirect_params.is_indirect,
                                                   S().draw_indirect_params.tessellate_quads);
#endif
        ++started;
        return true;
    });
    if (draws > 0) {
        last_scan_draws = draws;
        draws_since_scan = 0;
        // Back to the draw being processed.
        S().draw_indirect_params = params;
        if (restore && evaluated > 0) {
            RefreshGraphicsKey();
        }
    }
#ifndef NDEBUG
    // One summary every 2 s instead of a line per read.
    auto& stats = read_ahead_stats;
    const auto now = std::chrono::steady_clock::now();
    ++stats.scans;
    stats.draws += draws;
    stats.evaluated += evaluated;
    stats.started += started;
    stats.ms += std::chrono::duration<double, std::milli>(now - start).count();
    if (now - stats.since >= std::chrono::seconds{2}) {
        if (stats.draws > 0) {
            LOG_WARNING(Render_Vulkan,
                        "Pipeline read-ahead in {:.1f} s: {} reads, {} draws read, {} evaluated, "
                        "{} builds started, {:.1f} ms, {} pending",
                        std::chrono::duration<double>(now - stats.since).count(), stats.scans,
                        stats.draws, stats.evaluated, stats.started, stats.ms,
                        pending_builds.size());
        }
        stats = {};
        stats.since = now;
    }
#endif
}
thread_local std::vector<std::shared_ptr<PipelineCache::TranslateJob>>
    PipelineCache::unlocked_translations;

thread_local std::vector<std::shared_future<PipelineCache::StoredListing>>
    PipelineCache::unlocked_listings;


bool PipelineCache::DirectOnlyRetryProgram(u64 hash) const {
    const auto program = program_cache.find(hash);
    if (program == program_cache.end() || !program->second) return false;
    for (const auto& module : program->second->modules) {
        if (!module.info || !module.spec.fetch_shader_data.Empty() ||
            !DirectOnlyRetryInputs(module.info->srt_info.walker_func != nullptr,
                module.info->has_fetch_shader, bool(module.info->translated_fetch_shader))) return false;
    }
    const auto direct_jobs = [hash](const auto& map) {
        const auto found = map.find(hash);
        if (found == map.end()) return true;
        return std::ranges::all_of(found->second, [](const auto& job) {
            return job->retry_direct_only;
        });
    };
    return direct_jobs(translate_jobs) && direct_jobs(ready_translations);
}

bool PipelineCache::CaptureBlockedAheadInputs(const AmdGpu::Regs& regs, BlockedAheadState& state) {
#ifndef RYTY_GPU
    return false; // No guarded guest reader is available here.
#else
    constexpr size_t MaxProgramBytes = 64 * 1024;
    constexpr size_t MaxStateBytes = 256 * 1024;
    if (!DirectOnlyRetryLayout(regs.stage_enable.raw == AmdGpu::ShaderStageEnable::VgtStages::Vs))
        return false;
    size_t active = 0;
    state.bytes = state.ranges.capacity() * sizeof(u32);
    for (u32 stage = 0; stage < state.stages.size(); ++stage) {
        if (!regs.stage_enable.IsStageEnabled(stage)) continue;
        const auto* pgm = regs.ProgramForStage(stage);
        if (!pgm || !pgm->Address<VAddr>()) return false;
        const VAddr base = pgm->Address<VAddr>();
        auto program = CaptureShaderSnapshot<AmdGpu::BinaryInfo>(
            base, [](void* dst, uintptr_t address, size_t size) {
                return Core::RytyMemory::GuardedCopy(dst, reinterpret_cast<const void*>(address), size);
            }, MaxProgramBytes);
        if (!program) return false;
        if (!DirectOnlyRetryProgram(program->hash)) return false;
        bool direct_owned_job = false;
        const auto jobs = translate_jobs.find(program->hash);
        if (jobs != translate_jobs.end()) {
            for (const auto& job : jobs->second) {
                if (OwnedRetryJobMatches(stage, base, pgm->user_data, program->code,
                                         u32(job->hw_stage), job->code_base, job->user_data,
                                         job->code_copy, job->retry_direct_only)) {
                    direct_owned_job = true;
                    break;
                }
            }
        }
        // Only direct user data is replayed. A walker, fetch shader or missing
        // prepared stage can follow guest pointers after the state is retained.
        if (!direct_owned_job) return false;
        BlockedAheadState::Stage owned;
        owned.program = std::move(*program);
        owned.flat.assign(pgm->user_data.begin(), pgm->user_data.end());
        state.bytes += owned.program.code.capacity() * sizeof(u32) + owned.flat.capacity() * sizeof(u32);
        if (state.bytes > MaxStateBytes) return false;
        state.stages[stage] = std::move(owned);
        ++active;
    }
    return active != 0;
#endif
}

void PipelineCache::BuildQueuedStates(const DrawIndirectParams params, bool restore) {
    auto* states = liverpool->PipeReadAheadStates();
    if (!states || (states->Empty() && blocked_ahead_states.empty())) {
        return;
    }
    const auto start = std::chrono::steady_clock::now();
    if (!queued_state_regs) {
        // A queued state holds every register a key is built from; the others keep these values.
        queued_state_regs = std::make_unique<AmdGpu::Regs>(liverpool->DrawRegs());
    }
    Common::PhaseTimer eval_timer{Common::Phase::ReadAheadEval};
    const auto key = S().graphics_key;
    const bool key_was_legacy = S().key_uses_legacy; // D10: made again the same way below
    const auto* previous_regs = regs_override;
    u32 evaluated = 0;
    u32 started = 0;
    // Check time and the required build between states. One key evaluation cannot be preempted.
    static thread_local ReadAheadBudget read_ahead_budget;
    const bool waiting = restore || Common::CompileCoresWide();
    const auto budget = read_ahead_budget.Deadline(start, waiting);
    if (!budget) return;
    SCOPE_EXIT {
        if (!waiting) read_ahead_budget.Charge(start, std::chrono::steady_clock::now(), false);
    };
    std::exception_ptr restore_error;
    {
    SCOPE_EXIT {
        regs_override = previous_regs;
        try {
            S().draw_indirect_params = params;
            if (restore && evaluated > 0) {
                const bool was_forced = force_legacy;
                SCOPE_EXIT { force_legacy = was_forced; };
                force_legacy = key_was_legacy && legacy_fallback;
                RefreshGraphicsKey();
                ASSERT_MSG(S().graphics_key == key, "Read-ahead changed the current pipeline key");
            }
        } catch (...) {
            restore_error = std::current_exception();
        }
    };
    const auto in_budget = [&] {
        return std::chrono::steady_clock::now() < *budget && (!restore || evaluated < 64) &&
               (!t_required_pipeline_build ||
                t_required_pipeline_build->wait_for(std::chrono::microseconds{0}) !=
                    std::future_status::ready);
    };
#ifndef NDEBUG
    AmdGpu::ReadAheadPair::Metadata pair_metadata{};
#endif
    const auto evaluate = [&] {
        ++evaluated;
        S().draw_indirect_params = {};
        read_ahead_blocked = false;
        const bool valid = TrySpeculativeKey(regs_override, queued_state_regs.get(),
                                             [&] { return RefreshGraphicsKey(); });
#ifndef NDEBUG
        if (valid) if (auto* trace = KeyTrace())
            trace->Prediction(pair_metadata.token, S().graphics_key, KeyTracePrograms(S().infos));
#endif
        if (!valid || !HasSupportedColorTargets() || graphics_pipelines.contains(S().graphics_key)) {
            return !read_ahead_blocked;
        }
        if (const auto pending = pending_builds.find(S().graphics_key);
            pending != pending_builds.end()) {
            // PERF-038: a stored pipeline still waiting in the background queue is needed soon;
            // build it now from this draw's state instead.
            if (pending->second->preloading && CancelBuild(*pending->second)) {
                pending.value() = StartPipelineBuild(false);
#ifndef NDEBUG
                ++prewarm_stats.promoted;
                if (auto* trace = KeyTrace()) trace->Ahead(S().graphics_key, KeyTracePrograms(S().infos),
                                                           S().draw_indirect_params.is_indirect,
                                                           S().draw_indirect_params.tessellate_quads);
#endif
                ++started;
            }
            return true;
        }
        pending_builds.emplace(S().graphics_key, StartPipelineBuild(false));
#ifndef NDEBUG
        if (auto* trace = KeyTrace()) trace->Ahead(S().graphics_key, KeyTracePrograms(S().infos),
                                                   S().draw_indirect_params.is_indirect,
                                                   S().draw_indirect_params.tessellate_quads);
#endif
        ++started;
        return true;
    };
    // FIX-SGT-007 (shadgt7's FIX-GT7-015, lost in the merge): blocked states are retried only
    // while a draw waits for its pipeline or a state is restored (the game stopped, as at a new
    // track's start, which they are for). Retried during play, up to 3 s after their draw, their
    // user data had moved on: in a GT7 race they started ~500 builds a second of keys no draw
    // asked for, compiled by the workers for minutes. Otherwise they are dropped once 3 s old,
    // as before. SHADGT_READ_AHEAD_RETRY_ALWAYS=1: retried whenever, as PERF-311 did.
    static const bool retry_always = [] {
        const char* env = std::getenv("SHADGT_READ_AHEAD_RETRY_ALWAYS");
        return env && env[0] == '1';
    }();
    if (RetryBlockedReadAhead() && !retry_always && !waiting) {
        blocked_ahead_states.ExpireOld(std::chrono::steady_clock::now());
    }
    if (RetryBlockedReadAhead() && (waiting || retry_always) && !force_legacy && !fallback_nested) {
        const auto now = std::chrono::steady_clock::now();
        for (size_t remaining = blocked_ahead_states.size(); remaining && in_budget(); --remaining) {
            auto item = blocked_ahead_states.TakeReady(now);
            if (!item) break;
            auto blocked = std::move(*item);
            if (!RestoreRetryRegisters(queued_state_regs->reg_array, blocked.ranges)) continue;
            const auto* previous_inputs = std::exchange(retry_ahead_inputs, &blocked);
            SCOPE_EXIT { retry_ahead_inputs = previous_inputs; };
#ifndef NDEBUG
            pair_metadata = {}; // Retried state has no directly paired draw token.
#endif
            if (!evaluate()) {
                blocked_ahead_states.Retry(std::move(blocked), now);
            }
        }
    } else if (!RetryBlockedReadAhead()) {
        blocked_ahead_states.clear();
    }
    while (in_budget() && states->Take(queued_state_regs->reg_array
#ifndef NDEBUG
                                      , &pair_metadata
#endif
                                      )) {
#ifndef NDEBUG
        if (auto* trace = KeyTrace()) trace->Dequeued(pair_metadata,
            AmdGpu::ReadAheadPair::recorder_started.load(std::memory_order_acquire));
#endif
        if (!evaluate() && RetryBlockedReadAhead()) {
            // FIX-GT7-005: hull constants are mutable and cannot safely be retried later.
            using Stages = AmdGpu::ShaderStageEnable::VgtStages;
            const auto stages = queued_state_regs->stage_enable.raw;
            if (stages == Stages::LsHs || stages == Stages::LsHsEsGs) {
#ifndef NDEBUG
                ++queued_state_stats.retry_unproven;
#endif
                continue;
            }
            try {
                BlockedAheadState blocked;
                blocked.first = std::chrono::steady_clock::now();
                blocked.next = blocked.first + std::chrono::milliseconds{5};
                blocked.ranges = CaptureRetryRegisters(queued_state_regs->reg_array);
                if (blocked.ranges.empty()) continue;
                [[maybe_unused]] const bool retained = CaptureBlockedAheadInputs(*queued_state_regs, blocked) &&
                                      blocked_ahead_states.Keep(std::move(blocked));
#ifndef NDEBUG
                ++(retained ? queued_state_stats.retry_retained : queued_state_stats.retry_unproven);
#endif
            } catch (const std::bad_alloc&) {
                // Read-ahead is optional; a required draw still evaluates normally.
            }
        }
    }
    if (started > 0 && build_workers) {
        // PERF-038: the game needs pipelines; background builds wait.
        build_workers->PauseBackground(std::chrono::steady_clock::now() + std::chrono::seconds{2});
    }
    } // Scope guard restores the current draw state before any return.
    if (restore_error) std::rethrow_exception(restore_error);
#ifndef NDEBUG
    auto& stats = queued_state_stats;
    const auto now = std::chrono::steady_clock::now();
    stats.evaluated += evaluated;
    stats.started += started;
    stats.ms += std::chrono::duration<double, std::milli>(now - start).count();
    if (now - stats.since >= std::chrono::seconds{2}) {
        const auto reached = states->TakeDropStats();
        LOG_WARNING(Render_Vulkan,
                    "PERF-034 pipeline read-ahead in {:.1f} s: {} draw states from the command "
                    "thread evaluated, {} builds started, {:.1f} ms; {} draws waited for a build "
                    "({:.1f} ms); {} pending; owned retries retained {}, unproven {}; new shader requests deferred {}; queued reached dropped {}, decoded returned {}, scan returned {}",
                    std::chrono::duration<double>(now - stats.since).count(), stats.evaluated,
                    stats.started, stats.ms, stats.waits, stats.wait_ms, pending_builds.size(),
                    stats.retry_retained, stats.retry_unproven, stats.new_shader_deferred,
                    reached.dropped, reached.returned_decoded, reached.returned_scan);
        ReportKeyTrace();
        stats = {};
        stats.since = now;
    }
#endif
}

void PipelineCache::WaitForBuild(PipelineBuild& build, const DrawIndirectParams params) {
    using namespace std::chrono_literals;
    const auto* inherited_required = t_required_pipeline_build;
    t_required_pipeline_build = nullptr;
    SCOPE_EXIT { t_required_pipeline_build = inherited_required; };
    // Limit this context to required-wait evaluation; batching retains its own policy.
    const auto evaluate_required = [&] {
        const auto* previous = t_required_pipeline_build;
        t_required_pipeline_build = &build.done;
        SCOPE_EXIT { t_required_pipeline_build = previous; };
        BuildQueuedStates(params, true);
    };
    // Do not evaluate unrelated queued states before checking a completed build.
    if (build.done.wait_for(std::chrono::microseconds{0}) != std::future_status::ready) {
        evaluate_required();
    }
    // An urgent build goes to the front of the compiler queue. While it is pending this
    // thread can discover more builds, but it never claims a compiler job itself.
    if (build.urgent) {
        const auto grace = std::chrono::steady_clock::now() + 200us;
        while (!build.started.load() && std::chrono::steady_clock::now() < grace) {
            std::this_thread::yield();
        }
    }
    while (build.done.wait_for(500us) != std::future_status::ready) {
        evaluate_required();
    }
#ifdef RYTY_GPU
    // PERF-101: GPU.compile_batch_ms (launcher "Shader compile batching"): with the game paused
    // for a compile anyway, the builds of the upcoming draws the command thread read ahead are
    // finished in the same pause, up to that long, so later draws pause less often.
    static const u32 batch_ms = static_cast<u32>(std::max(0, EmulatorSettings.GetCompileBatchMs()));
    if (batch_ms != 0 && !AsyncPipelines() && build_workers) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{batch_ms};
        BuildQueuedStates(params, true);
        while (!build_workers->ForegroundIdle() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(500us);
            BuildQueuedStates(params, true);
        }
    }
#endif
}

} // namespace Vulkan
