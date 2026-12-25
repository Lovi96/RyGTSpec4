// REFACTOR-SGT-308: PipelineCache's pipeline builds, skipped builds and catch-up, moved from vk_pipeline_cache.cpp.
#include "common/read_once.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache_internal.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache_files.h"
#include "video_core/renderer_vulkan/compile_play_policy.h"
#include "video_core/renderer_vulkan/shader_work.h"

namespace Vulkan {


const AmdGpu::Regs& PipelineCache::Regs() const {
    return regs_override ? *regs_override : liverpool->DrawRegs();
}

bool PipelineCache::HasSupportedColorTargets() const {
    if (S().graphics_key.num_color_attachments > AmdGpu::NUM_COLOR_BUFFERS) {
        return false;
    }
    for (u32 cb = 0; cb < S().graphics_key.num_color_attachments; ++cb) {
        const auto& color_buffer = S().graphics_key.color_buffers[cb];
        if (color_buffer.data_format != AmdGpu::DataFormat::FormatInvalid &&
            Vulkan::LiverpoolToVK::TrySurfaceFormat(
                color_buffer.data_format, color_buffer.num_format) == vk::Format::eUndefined) {
            return false;
        }
    }
    return true;
}

std::shared_ptr<PipelineCache::PipelineBuild> PipelineCache::MakePipelineBuild() {
    auto build = std::make_shared<PipelineBuild>();
    build->key = S().graphics_key;
    for (size_t stage = 0; stage < MaxShaderStages; ++stage) {
        if (!S().infos[stage]) {
            continue;
        }
        auto& copy = build->info_copies[stage];
        copy = *S().infos[stage];
        build->user_data[stage].assign(copy.user_data.begin(), copy.user_data.end());
        copy.user_data = build->user_data[stage];
        build->infos[stage] = &copy;
        build->canonical[stage] = S().infos[stage];
    }
    build->runtime_infos = S().runtime_infos;
    if (S().fetch_shader) {
        build->fetch = *S().fetch_shader;
    }
    build->modules = S().modules;
    build->done = build->promise.get_future().share();
    build->queued = std::chrono::steady_clock::now();
    build->remember = !S().key_uses_legacy; // FIX-SGT-086 (the precompile's builds are left out)
    return build;
}

// FIX-SGT-086 (SHADGT_KEYS_AT_BUILD_END, on unless 0): a pipeline's key was stored only when a draw
// installed it. A draw skipped while its pipeline was building (PERF-076) that never came back
// (a one-off picture, a loading screen, the first frames of a race) left a built pipeline and no
// key: on 11-21, a cold GT7 session built 1,135 pipelines in game and kept 395 keys, and a
// session started from its store with every stored pipeline built at the splash still built 718
// pipelines of known shaders in game. Now a pipeline built for a draw is stored once built; the
// read-ahead builds only real draws ahead in the command stream, so they are kept too. Compute
// pipelines still keep their key only when a dispatch installs them.
static bool KeysAtBuildEnd() {
    static constinit Common::ReadOnce<bool> on_once;
    const bool on = on_once([] {
        const char* env = std::getenv("SHADGT_KEYS_AT_BUILD_END");
        return !(env && env[0] == '0');
    });
    return on;
}

void PipelineCache::FinishBuild(PipelineBuild& build) {
    if (!build.started.exchange(true)) {
      ShaderCapture::TourStepScope tour_step{build.tour_step}; // FEAT-SGT-324
      // FIX-SGT-411: built or failed, no longer new-shader work (a built one may wait for its draw).
      SCOPE_EXIT { build.new_shader_work.Release(); };
      const bool diag = DiagPrecompile();
      const auto diag_start = std::chrono::steady_clock::now();
      if (diag) ++g_diag_in_flight;
      SCOPE_EXIT {
          if (diag) {
              --g_diag_in_flight;
              ++g_diag_built;
              const u64 us = u64(std::chrono::duration_cast<std::chrono::microseconds>(
                  std::chrono::steady_clock::now() - diag_start).count());
              g_diag_build_us += us;
              if (!build.preloading) {
                  // Built for play, not by the precompile: their cost is what a player sees.
                  static std::atomic<u64> count{}, total_us{}, max_us{};
                  total_us += us;
                  u64 seen = max_us.load();
                  while (us > seen && !max_us.compare_exchange_weak(seen, us)) {}
                  if (const u64 c = ++count; c % 50 == 0) {
                      LOG_WARNING(Render_Vulkan, "PRECOMPILE-DIAG in game: {} pipelines built, "
                                  "{:.0f} ms each on average, longest {:.0f} ms", c,
                                  double(total_us.load()) / 1000.0 / double(c),
                                  double(max_us.load()) / 1000.0);
                  }
              }
          }
      };
      const bool foreground = build.urgent.load(std::memory_order_acquire);
      const bool foreground_compile = foreground && ForegroundCompileOn(); // PERF-GT7-032 (port)
      if (foreground_compile) Common::BeginForegroundCompile();
      SCOPE_EXIT { if (foreground_compile) Common::EndForegroundCompile(); };
      // FIX-419-GTS (follows FIX-GT7-030): a build a draw waits for does not wait for another
      // build's shared libraries.
      g_pipeline_build_urgent = foreground;
      SCOPE_EXIT { g_pipeline_build_urgent = false; };
      g_pipeline_libraries_only = build.libraries_only; // FEAT-GTS-470
      SCOPE_EXIT { g_pipeline_libraries_only = false; };
      try {
        const u32 dropped_before = PipelineCacheFiles::detail::DroppedHere();
        build.pipeline = std::make_unique<GraphicsPipeline>(
            instance, scheduler, desc_heap, profile, build.key, *pipeline_cache, build.infos,
            build.runtime_infos, build.fetch ? &*build.fetch : nullptr, build.modules, build.sdata,
            build.preloading, build.try_whole_binary);
        // FIX-GT7-911: built, but its refused file went and none was written: not in the record, so the next start builds and writes it.
        if (PipelineCacheFiles::detail::DroppedHere() != dropped_before && !build.stored_name.empty()) {
            std::scoped_lock lk{precompiled_mutex};
            precompiled.erase(build.stored_name);
            build.stored_name.clear();
        }
        // The copies were only needed while building; draws use the cached infos.
        build.pipeline->SetStageInfos(build.canonical);
        build.info_copies = {};
        build.user_data = {};
        // FIX-SGT-086: stored before the build is published, while only this thread uses it
        // (the store's writes go through its own locked queue). A failed write never fails
        // the build.
        if (build.remember && !build.preloading && !build.libraries_only && KeysAtBuildEnd()) {
            try {
                RegisterPipelineData(build.key, std::hash<GraphicsPipelineKey>{}(build.key),
                                     build.sdata);
            } catch (...) {
            }
        }
        build.promise.set_value();
      } catch (...) {
        // Publish failures as well as success: no stranded waiter or exception escaping a
        // worker thread. The command thread observes the exception through done.get().
        build.promise.set_exception(std::current_exception());
      }
    }
}

void PipelineCache::NoteAsyncSkip(const std::shared_ptr<PipelineBuild>& build, bool again) {
    if (t_promote_skipped) {
        // FIX-SGT-048: every skip of a draw whose build is pending comes through here.
        PromoteSkippedBuild(build);
        t_promote_stop = "its pipeline build";
    }
    catch_up_skips.fetch_add(1, std::memory_order_relaxed);
    ShaderWork::skipped.fetch_add(1, std::memory_order_relaxed);
    build->skips.fetch_add(1, std::memory_order_relaxed);
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    build->last_skip_ms.store(std::chrono::duration_cast<std::chrono::milliseconds>(now).count(), std::memory_order_relaxed);
    if (again && build_workers && !build->started.load(std::memory_order_acquire) &&
        !build->bumped.exchange(true)) {
        try {
            { std::scoped_lock lock{on_screen_mutex}; on_screen.push_back(build); }
            // The chosen build is not known until this job runs, so reserve the heavy slot.
            build_workers->Push([this] { BuildOnScreen(); }, BuildQueue::Kind::Screen, true, true);
        } catch (const std::exception&) {
            std::scoped_lock lock{on_screen_mutex};
            std::erase(on_screen, build);
            build->bumped.store(false, std::memory_order_release);
        }
    }
}

bool PipelineCache::SkippedReadFirst() {
    // FIX-SGT-048: see skipped_picture_read.h. SHADGT_SKIPPED_READ_FIRST=0: as before.
    static constinit Common::ReadOnce<bool> on_once;
    const bool on = on_once([] {
        const char* env = std::getenv("SHADGT_SKIPPED_READ_FIRST");
        return !(env && env[0] == '0');
    });
    return on;
}

void PipelineCache::PromoteSkippedBuild(const std::shared_ptr<PipelineBuild>& build) {
    // FIX-SGT-048: a draw into a picture read while all its draws were skipped. Its build goes
    // to the front of the queue, once. Not `urgent`: that would also build it above normal
    // priority (FinishBuild), and in a race the compiles stay below the game's threads. The job
    // left in its old place finds it started and does nothing (FinishBuild's claim).
    if (!build_workers || !SkippedPictureRead::ClaimPromotion(*build)) {
        return;
    }
    QueueBuild(build, BuildQueue::Kind::Urgent);
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-356: diagnostics builds only
    static std::atomic<u32> logged{};
    if (const u32 n = logged++; n < 64 || n % 500 == 0) {
        const auto* fragment = build->infos[u32(Shader::SwStage::Fragment)];
        const auto* vertex = build->infos[u32(Shader::SwStage::Vertex)];
        LOG_WARNING(Render_Vulkan,
                    "FIX-SGT-048: pipeline of vs {:#x} ps {:#x} moved to the front of the build "
                    "queue: its draws were skipped and their picture read ({} so far)",
                    vertex ? vertex->pgm_hash : 0, fragment ? fragment->pgm_hash : 0, n + 1);
    }
#endif
}

#ifdef RYTY_GPU
void PipelineCache::PromoteHudBuild(const std::shared_ptr<PipelineBuild>& build) {
    // FIX-SGT-279: in a race a draw goes on without its new pipeline and is skipped until a worker
    // has built it, its build queued in draw order behind everything asked for before it. After a
    // car-heavy menu or a new track that is hundreds of builds, and the HUD (the race's timer,
    // positions, the car's gauges) stayed missing or half drawn until they were done. A draw into a
    // display buffer (GT7 and GT Sport draw their HUD there, over the finished scene) has its build
    // moved to the front of the queue, once. Not `urgent`: that would also compile it above normal
    // priority (FinishBuild), and in a race the compiles stay below the game's threads. The job
    // left in its old place finds it started and does nothing. SHADGT_HUD_BUILDS_FIRST=0: in order.
    static constinit Common::ReadOnce<bool> on_once;
    const bool on = on_once([] {
        const char* env = std::getenv("SHADGT_HUD_BUILDS_FIRST");
        return !(env && env[0] == '0');
    });
    if (!on || !build_workers || build->started.load(std::memory_order_acquire)) {
        return;
    }
    const auto& cb0 = Regs().color_buffers[0];
    if (!cb0 || !Ryty::IsDisplayAddress(cb0.Address()) || build->promoted.exchange(true)) {
        return;
    }
    QueueBuild(build, BuildQueue::Kind::Urgent);
    static std::atomic<u32> logged{};
    if (const u32 n = logged++; n < 16 || n % 500 == 0) {
        const auto* fragment = build->infos[u32(Shader::SwStage::Fragment)];
        const auto* vertex = build->infos[u32(Shader::SwStage::Vertex)];
        LOG_INFO(Render_Vulkan,
                 "FIX-SGT-279: HUD pipeline of vs {:#x} ps {:#x} moved to the front of the build "
                 "queue ({} so far)",
                 vertex ? vertex->pgm_hash : 0, fragment ? fragment->pgm_hash : 0, n + 1);
    }
}
#endif

void PipelineCache::BuildOnScreen() {
    std::shared_ptr<PipelineBuild> best;
    {
        std::scoped_lock lock{on_screen_mutex};
        std::erase_if(on_screen, [](const auto& build) { return build->started.load(std::memory_order_acquire); });
        const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        auto chosen = on_screen.end();
        std::pair<bool, u64> best_score{};
        for (auto it = on_screen.begin(); it != on_screen.end(); ++it) {
            const auto score = std::pair{now - (*it)->last_skip_ms.load(std::memory_order_relaxed) <= 1000,
                                         (*it)->skips.load(std::memory_order_relaxed)};
            if (chosen == on_screen.end() || score > best_score) { chosen = it; best_score = score; }
        }
        if (chosen != on_screen.end()) { best = std::move(*chosen); on_screen.erase(chosen); }
    }
    if (best) FinishBuild(*best);
}

// FIX-GTS-516: PERF-GTS-494 made the play state the race's own wherever GAME-006's race signal
// exists, menus included: there the game was never "in play". shadgt7 measured it by frame time
// everywhere, so a heavy menu scene (GT7's dealership, at a cold start under 50 fps) counted as
// play: one-off draws waited 12 ms a frame at most and were skipped after. Out of play the rules
// made for Scapes' photos apply (FIX-GT7-131 layouts, FIX-GT7-135 texture levels waiting whatever
// the budget, 40 ms a frame): with shaders not compiled the dealership stopped up to 1.3 s a draw
// and its guest clocks were held 24 s in 3 minutes (DIAG-GTS-515), D-pad presses lost. Now the
// race's state applies in a race session only (RytyGtsInRace: its loading and pre-race screen stay
// out of play, as PERF-GTS-494 wants); elsewhere the frame-time measure. SHADGT_MENU_PLAY_MEASURE=0:
// the race's state everywhere, as before.
// FIX-GTS-531: a GT Sport replay that plays is in play too (its loading is not): out of play, the
// pipelines its first seconds lacked were waited for one draw at a time (10-17 s at 1-9 fps).
static std::optional<bool> RacePlayState() {
#ifdef RYTY_GPU
    static const bool menu_measure = [] {
        const char* env = std::getenv("SHADGT_MENU_PLAY_MEASURE");
        return !(env && env[0] == '0');
    }();
    if (RytyRaceStartSignal() && (!menu_measure || RytyGtsInRace())) {
        return RytyRaceRunning() || RytyReplayPlaying();
    }
#endif
    return std::nullopt; // FIX-SGT-070: No applicable game signal: use the measured frame time.
}

// PERF-SGT-505 (SHADGT_RACE_ONLY_NARROW, on unless 0): out of a race slow frames alone don't hold
// the builds to a race's two at a time, see compile_play_policy.h.
static bool NarrowsBuilds(bool in_play, bool race_session) {
#ifdef RYTY_GPU
    static const bool races_only = [] {
        const char* env = std::getenv("SHADGT_RACE_ONLY_NARROW");
        return !(env && env[0] == '0');
    }();
    return CompilePlay::NarrowsBuilds(in_play, race_session, RytyRaceStartSignal(), races_only);
#else
    return CompilePlay::NarrowsBuilds(in_play, race_session, false, false);
#endif
}

// Once per poll, after the play state is known. A race session that begins or ends while the game
// counts as in play changes the answer too, so it is not asked only when that state changes.
void PipelineCache::NarrowBuildsInRace(bool race_session) {
    const bool narrow = NarrowsBuilds(catch_up.in_play, race_session);
    if (narrow == catch_up.narrow) return;
    catch_up.narrow = narrow;
    build_workers->SetInPlay(narrow); // FIX-GT7-109 (port)
    LOG_INFO(Render_Vulkan, "PERF-SGT-505: pipeline builds {}",
             narrow ? "held to a race's few at a time" : "no longer held back");
}

void PipelineCache::UpdateCatchUp(std::chrono::steady_clock::time_point now) {
    static const bool enabled = [] { const char* v = std::getenv("SHADGT_COMPILE_CATCH_UP"); return !(v && v[0] == '0'); }();
    static const bool paced = [] { const char* v = std::getenv("SHADGT_CATCH_UP_PACE"); return !(v && v[0] == '0'); }();
    if (!build_workers) return;
    std::unique_lock lock{catch_up_mutex, std::try_to_lock};
    if (!lock.owns_lock()) return;
    auto& state = catch_up;
    // FIX-GT7-109: in play (15 frames a second or more, each over 19 ms: a race, not a 60 fps
    // menu), background compiles that read g_game_in_play pause. FIX-GT7-120: once in play, a
    // heavy scene keeps it so at any speed (SHADGT_PLAY_HOLD_DRAWS=<draws a frame>, 1000; 0: frame
    // time only). Measured whatever SHADGT_COMPILE_CATCH_UP says.
    {
        const auto race_play = RacePlayState();
        const auto totals = Common::GetGameFrameTotals();
        const u64 draws = Common::GetWorkCounters().draws.load(std::memory_order_relaxed);
        if (state.play_window == std::chrono::steady_clock::time_point{}) {
            state.play_window = now;
            state.play_frames = totals.frames;
            state.play_us = totals.us;
            state.play_draws = draws;
        } else if (now - state.play_window >= std::chrono::seconds{1}) {
            const u64 frames = totals.frames - state.play_frames;
            const double ms =
                frames ? double(totals.us - state.play_us) / 1000.0 / double(frames) : 1000.0;
            const double draws_a_frame =
                frames ? double(draws - state.play_draws) / double(frames) : 0.0;
            state.play_window = now;
            state.play_frames = totals.frames;
            state.play_us = totals.us;
            state.play_draws = draws;
            static const double hold_draws = [] {
                const char* env = std::getenv("SHADGT_PLAY_HOLD_DRAWS");
                return env && *env ? std::strtod(env, nullptr) : 1000.0;
            }();
            const double fps = 1000.0 / std::max(ms, 0.001);
            const bool slow = state.in_play ? ms > 17.5 : ms > 19.0;
            const bool held = state.in_play && hold_draws > 0.0 && draws_a_frame >= hold_draws;
            // PERF-GTS-494: in a race session with GAME-006's hook, the play state is the
            // race's own (from its start countdown to its finish), see below. Elsewhere
            // (menus, Scapes, without the hook or with SHADGT_RACE_START_SIGNAL=0): the
            // frame-time measure above.
            // FIX-GTS-516: the race's state only in a race session; out of one (menus, GT7's
            // dealership, Scapes) the frame-time measure, as shadgt7 always did.
            bool measured = fps >= 5.0 && (slow || held);
            // FIX-GTS-519: a stall (under 5 frames a second) while in play keeps play for
            // SHADGT_PLAY_STALL_HOLD_MS (3000; 0: as before); only a longer one counts as a load.
            // In GT7's dealership with shaders not compiled each stall turned play off, which
            // turned on the waits without a deadline (FIX-GT7-135, harmful kinds) and the next
            // stall: play went off and on every second (DIAG-GTS-518, 6.7 s of draws waited for).
            static const auto stall_hold = std::chrono::milliseconds{[] {
                const char* env = std::getenv("SHADGT_PLAY_STALL_HOLD_MS");
                return env && *env ? std::strtol(env, nullptr, 10) : 3000L;
            }()};
            if (fps < 5.0 && state.in_play && stall_hold.count() > 0) {
                if (state.stall_since == std::chrono::steady_clock::time_point{}) {
                    state.stall_since = now;
                }
                measured = now - state.stall_since < stall_hold;
            } else {
                state.stall_since = {};
            }
            const bool play = race_play.value_or(measured);
            g_game_in_play.store(play, std::memory_order_relaxed);
            if (play != state.in_play) {
                state.in_play = play;
                LOG_INFO(Render_Vulkan,
                         "FIX-GT7-109: the game at {:.1f} ms a frame, {:.0f} draws a frame: {}",
                         ms, draws_a_frame, play ? "in play" : "not in play");
            }
        }
        // PERF-GTS-494: the race's own state applies at once, not at the next second: the
        // loading and the pre-race screen are not play (the compiles are not held back there,
        // every core once many draws wait, FIX-GT7-106); from the countdown, two builds at once
        // below normal priority, the frame rate first.
        if (race_play.has_value()) {
            const bool play = *race_play;
            g_game_in_play.store(play, std::memory_order_relaxed);
            if (play != state.in_play) {
                state.in_play = play;
                LOG_INFO(Render_Vulkan, "PERF-GTS-494: the race {}: {}",
                         play ? "starts" : "is not running", play ? "in play" : "not in play");
            }
        }
        NarrowBuildsInRace(race_play.has_value()); // PERF-SGT-505
    }
    ReportRaceMissing(now); // PERF-GTS-493
    // FIX-GT7-106 (port): while many draws on screen wait for their pipelines (a first GT7 race:
    // ~1,600, the road side, trees and sky missing for minutes), compiles use every core, as wide
    // as a catch-up, below normal priority, until few are left. On 3 cores the world filled in
    // at ~3.5 pipelines a second, on every core at ~7. The catch-up alone ended after a second
    // there: it counts skips, not the builds still owed. Never in play (FIX-GT7-109): with
    // compiles on every core the game's and the renderer's threads shared their cores. The
    // condition is what the game shows (draws owed a pipeline), so it applies to both games.
    // SHADGT_COMPILE_BACKLOG=<n>: from n draws (256 by default, off below n / 4), 0 never.
    static const size_t backlog_enter = [] {
        const char* env = std::getenv("SHADGT_COMPILE_BACKLOG");
        return env && *env ? size_t(std::strtoull(env, nullptr, 10)) : size_t{256};
    }();
    if (backlog_enter != 0 && now - state.backlog_checked >= std::chrono::milliseconds{250}) {
        state.backlog_checked = now;
        size_t waiting = 0;
        {
            std::scoped_lock lk2{on_screen_mutex};
            waiting = on_screen.size();
        }
        const bool want = (waiting >= backlog_enter ||
                           (state.backlog && waiting > backlog_enter / 4)) &&
                          !state.narrow; // PERF-SGT-505 (was: in play)
        if (want != state.backlog && build_workers->SetBacklog(want)) {
            state.backlog = want;
            LOG_WARNING(Render_Vulkan,
                        "FIX-GT7-106: {} draws on screen wait for their pipelines: compiles {}",
                        waiting,
                        want ? "on every core, below normal priority" : "back to their cores");
        }
    }
    if (!enabled) return;
    if (state.window == std::chrono::steady_clock::time_point{}) { state.window = now; return; }
    const auto elapsed = now - state.window;
    if (elapsed < std::chrono::milliseconds{250}) return;
    const double rate = double(catch_up_skips.exchange(0, std::memory_order_relaxed)) / std::chrono::duration<double>(elapsed).count();
    state.window = now;
    if (!state.on && rate >= 3000.0) {
        state.calm = 0; state.stepped_back = false;
        state.on = build_workers->SetCatchUp(true);
    } else if (state.on) {
        state.calm = rate < 1000.0 ? state.calm + 1 : 0;
        if (state.calm >= 4) {
            state.on = false;
            if (!state.stepped_back) build_workers->SetCatchUp(false);
        }
    }
    if (!paced) return;
    const auto totals = Common::GetGameFrameTotals();
    if (state.pace_window == std::chrono::steady_clock::time_point{}) {
        state.pace_window = now; state.frames = totals.frames; state.us = totals.us;
        state.pace_limit = PipelineBuildWorkers::UsualWidth();
        return;
    }
    if (now - state.pace_window < std::chrono::seconds{1}) return;
    const u64 frames = totals.frames - state.frames;
    const double ms = frames ? double(totals.us - state.us) / 1000.0 / double(frames)
                             : std::chrono::duration<double, std::milli>(now - state.pace_window).count();
    state.pace_window = now; state.frames = totals.frames; state.us = totals.us;
    if (ms >= 80.0) { state.fast = 0; return; }
    if (ms > 34.0) {
        state.fast = 0;
        if (state.on && !state.stepped_back) {
            state.stepped_back = true;
            build_workers->SetCatchUp(false);
        } else if (state.pace_limit > 1 && build_workers->Busy()) {
            build_workers->SetPace(--state.pace_limit);
        }
    } else if (ms < 33.8 && ++state.fast >= 3) {
        state.fast = 0;
        const u32 usual = PipelineBuildWorkers::UsualWidth();
        if (state.pace_limit < usual) {
            ++state.pace_limit;
            build_workers->SetPace(state.pace_limit == usual ? UINT32_MAX : state.pace_limit);
        } else if (state.on && state.stepped_back) {
            if (build_workers->SetCatchUp(true)) state.stepped_back = false;
        }
    } else if (ms >= 33.8) state.fast = 0;
}

void PipelineCache::QueueBuild(const std::shared_ptr<PipelineBuild>& build, BuildQueue::Kind kind) {
    if (!build_workers) {
        build_workers = std::make_unique<PipelineBuildWorkers>();
    }
    auto job = [this, build] {
        if (!build->started.load()) {
            FinishBuild(*build);
        }
    };
    // PERF-171: tessellated pipelines (GT7's cars) are built before the other read-ahead
    // ones, so the cars appear first (after the builds of draws waiting, on screen or gone on
    // without their pipeline). SHADGT_TESS_FIRST=0 keeps them in order.
    static const bool tess_first = [] {
        const char* env = std::getenv("SHADGT_TESS_FIRST");
        return !(env && env[0] == '0');
    }();
    if (kind == BuildQueue::Kind::Normal && tess_first &&
        build->infos[u32(Shader::SwStage::TessellationControl)] != nullptr) {
        kind = BuildQueue::Kind::Tessellated;
    }
    // PERF-419-GTS (PERF-172): with SHADGT_TESS_BUILDS above 1 (the default 16), HeavyBuildGate's
    // memory check limits tessellated builds. PERF-SGT-271: the queue holds them back at the
    // same count, so no worker waits at that gate while other jobs are queued.
    build_workers->Push(std::move(job), kind, QueueTessellatedHeavy(*build));
}

bool PipelineCache::FinishBuildUnlocked(const std::shared_ptr<PipelineBuild>& build,
                                        std::chrono::steady_clock::time_point deadline) {
    // shadgt7 PERF-GT7-020 / FIX-GT7-109 interface. Without the lookup lock: builds it here
    // unless a worker started it (no deadline), or waits for a worker until `deadline`.
    if (!build) {
        return true;
    }
    if (deadline == std::chrono::steady_clock::time_point::max()) {
        FinishBuild(*build);
        build->done.wait();
        return true;
    }
    return build->done.wait_until(deadline) == std::future_status::ready;
}

std::shared_ptr<PipelineCache::PipelineBuild> PipelineCache::StartPipelineBuild(bool urgent, bool in_order) {
    auto build = MakePipelineBuild();
    // PERF-SGT-471: check the release history under the lookup lock, before the worker runs.
    // New pipelines go straight to libraries without a file probe.
    build->try_whole_binary = instance.IsPipelineBinaryWholeOnly() && instance.IsWholePrewarm() &&
                              instance.IsAmdRdna2() && released_graphics.contains(build->key);
    // FIX-SGT-411: a draw's build with a shader the store lacked shows the compile notice.
    if (std::ranges::any_of(build->infos, [](const Shader::Info* info) {
            return info && info->new_this_session;
        })) {
        build->new_shader_work.Take();
    }
    build->urgent = urgent && !in_order;
    // PERF-GT7-806: one the driver's cache has doesn't wait behind the new ones.
    const bool stored = (!urgent || in_order) && stored_known_ready.load(std::memory_order_acquire) && CacheHas(build->key);
    QueueBuild(build, stored ? BuildQueue::Kind::Stored : !urgent ? BuildQueue::Kind::Normal
                            : in_order ? BuildQueue::Kind::Soon : BuildQueue::Kind::Urgent);
    return build;
}

} // namespace Vulkan
