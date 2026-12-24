// REFACTOR-SGT-308: PipelineCache's pipeline owner release and trimming, moved from vk_pipeline_cache.cpp.
#include "video_core/renderer_vulkan/vk_pipeline_cache_internal.h"
#include "video_core/renderer_vulkan/stale_pipeline_builds.h" // FIX-SGT-395
#include "common/ryty_config.h"

namespace Vulkan {

namespace {
// FIX-SGT-404: FIX-SGT-395 and FIX-SGT-396 free memory by building or reading shaders again later,
// which costs a PC with RAM to spare: on with the launcher's 16 GB setting (GPU.system_ram_gb 16),
// off otherwise. SHADGT_PLAY_BUILD_MEMORY=1 or 0 decides instead.
bool PlayBuildMemory() {
    static const bool on = [] {
        if (const char* env = std::getenv("SHADGT_PLAY_BUILD_MEMORY"); env && *env) {
            return env[0] == '1';
        }
        const auto ram = Common::RytyGameConfigValue("system_ram_gb");
        return ram && std::strtoul(ram->c_str(), nullptr, 10) == 16;
    }();
    return on;
}
} // namespace

void PipelineCache::ReleaseCompletedPipelineOwners(std::vector<std::shared_ptr<const void>> owners) {
    static const bool batched = [] { // PERF-SGT-017
        const char* env = std::getenv("SHADGT_PIPELINE_OWNER_BATCH");
        return !(env && env[0] == '0');
    }();
    if (!batched) {
        PipelineRetirementWorker().Enqueue([owners = std::move(owners)] {});
        return;
    }
    if (owners.empty()) return;
    bool flush;
    {
        auto& batch = CompletedOwners();
        const auto now = std::chrono::steady_clock::now();
        std::scoped_lock lock{batch.mutex};
        if (batch.owners.empty()) batch.since = now;
        batch.owners.insert(batch.owners.end(), std::make_move_iterator(owners.begin()),
                            std::make_move_iterator(owners.end()));
        flush = batch.owners.size() >= 512 || now - batch.since >= std::chrono::milliseconds{100};
    }
    if (flush) FlushCompletedPipelineOwners();
}
std::shared_ptr<const void> PipelineCache::KeepAlive(const GraphicsPipeline* pipeline) const {
    if (!pipeline) return {};
    const auto it = graphics_pipelines.find(pipeline->GetGraphicsKey());
    ASSERT(it != graphics_pipelines.end() && it->second.get() == pipeline);
    return it->second;
}
std::shared_ptr<const void> PipelineCache::KeepAlive(const ComputePipeline* pipeline) const {
    if (!pipeline) return {};
    const auto it = compute_pipelines.find(compute_key);
    ASSERT(it != compute_pipelines.end() && it->second.get() == pipeline);
    return it->second;
}
void PipelineCache::SeenHousekeeping(u32 hits) {
    std::unique_lock lock{lookup_mutex};
    if (hits) NoteDrawsWithoutLookup(hits);
    if (catch_up_poll.Due()) {
        UpdateCatchUp(std::chrono::steady_clock::now());
    }
    BuildQueuedStates({}, false);
    InstallPrewarmed();
}

void PipelineCache::SeenRepin(std::vector<const Shader::Info*> infos) {
    // Made before the lock, and the old set freed after it: the recorder may want the lock for a lookup.
    std::ranges::sort(infos);
    infos.erase(std::unique(infos.begin(), infos.end()), infos.end());
    std::unordered_set<const Shader::Info*> pins{infos.begin(), infos.end()};
    std::unique_lock lock{lookup_mutex};
    seen_pins.swap(pins);
}

void PipelineCache::TrimUnusedPipelines() {
    using namespace std::chrono;
    const auto now = steady_clock::now();
    if (now - retention_last_scan < milliseconds{250}) return;
    retention_last_scan = now;
    // FIX-GTS-468: system RAM counts too. Driver pipeline memory is mostly there, and with
    // 16 GB the splash precompile's pipelines filled it while video memory still had room.
    bool ram_pressure = false;
    bool commit_pressure = false; // FIX-SGT-275
    u64 ram_available = 0;
    u64 commit_available = 0;
#ifdef _WIN32
    MEMORYSTATUSEX ram{};
    ram.dwLength = sizeof(ram);
    if (GlobalMemoryStatusEx(&ram)) {
        ram_available = ram.ullAvailPhys;
        commit_available = ram.ullAvailPageFile; // commit left, despite the name
        ram_pressure = SystemRamUnderPressure(ram.ullAvailPhys, ram.ullTotalPhys);
        commit_pressure = SystemCommitUnderPressure(ram.ullAvailPageFile, ram.ullTotalPageFile);
    }
#endif
    // FIX-SGT-275: RAM or commit; both mean the game is about to page or fail an allocation.
    const bool system_pressure = ram_pressure || commit_pressure;
    race_preload.commit_short.store(commit_pressure, std::memory_order_relaxed); // PERF-GT7-810
    // Retain reusable pipelines until the live device-local budget needs headroom.
    // VMA allocation totals omit driver-owned pipeline memory; query the driver.
    // Without budget reporting we cannot establish VRAM pressure (reports_budget below).
    vk::PhysicalDeviceMemoryBudgetPropertiesEXT budget{};
    const bool reports_budget = instance.CanReportMemoryUsage();
    vk::PhysicalDeviceMemoryProperties2 memory{.pNext = reports_budget ? &budget : nullptr};
#ifndef NDEBUG
    const auto budget_query_start = steady_clock::now();
#endif
    instance.GetPhysicalDevice().getMemoryProperties2(&memory);
#ifndef NDEBUG
    const auto budget_query_end = steady_clock::now();
    if (budget_query_end - budget_query_start >= milliseconds{1}) {
        LOG_WARNING(Render_Vulkan, "BUDGET-QUERY: pipeline retention {:.3f} ms",
                    duration<double, std::milli>(budget_query_end - budget_query_start).count());
    }
#endif
    u64 usage_bytes = 0;
    u64 budget_bytes = 0;
    for (u32 i = 0; i < memory.memoryProperties.memoryHeapCount; ++i) {
        const auto& heap = memory.memoryProperties.memoryHeaps[i];
        if (!(heap.flags & vk::MemoryHeapFlagBits::eDeviceLocal)) continue;
        usage_bytes += budget.heapUsage[i];
        budget_bytes += std::min<u64>(budget.heapBudget[i], heap.size);
    }
    const bool vram_pressure =
        reports_budget && PipelineRetentionUnderPressure(usage_bytes, budget_bytes);
    const bool under_pressure = vram_pressure || system_pressure;
    std::unique_lock lock{lookup_mutex, std::try_to_lock};
    if (!lock.owns_lock()) return;
    retention_now = now;
    if (PipelineRetirementWorker().PendingCount() >= 512) return;
    // FEAT-SGT-392: the preparation tour's step: what no draw used since a little before it goes,
    // pressure or not. Each step's pipelines are in the store and the driver's cache once built; kept,
    // the showroom pass held 9,000 of them and filled the system's commit (2026-12-07).
    const s64 tour_step = g_tour_step_retire.load(std::memory_order_relaxed);
    // Queued selections hold a shared reference; retirement cannot invalidate them.
    const size_t retire_batch = tour_step != 0 ? 256 : 128;
    // FIX-GTS-523: a pipeline unused for this long may be retired under pressure (it was 5 s). On
    // an 8 GB GPU GT7 is always within the reserve, so the trim ran all the time and retired every
    // pipeline five seconds out of view; back in view, its draw was skipped while it was rebuilt
    // and the scenery popped every 3-5 s. SHADGT_PIPELINE_IDLE_S sets it (5: as before).
    static const auto idle = [] {
        const char* env = std::getenv("SHADGT_PIPELINE_IDLE_S");
        return seconds{env && *env ? std::max<long long>(1, std::strtoll(env, nullptr, 10)) : 120};
    }();
    // FIX-SGT-275: the 120 s are for video memory, where an 8 GB GPU is under pressure all the
    // time. Under RAM or commit pressure everything seen in the last two minutes stayed: scrolling
    // through Brand Central's cars and then racing kept every one of their pipelines, commit grew
    // to the limit and the game paged and crashed. There a pipeline goes after 10 s unused
    // (SHADGT_PIPELINE_IDLE_RAM_S); a draw that needs it again rebuilds it from the driver cache.
    static const auto idle_ram = [] {
        const char* env = std::getenv("SHADGT_PIPELINE_IDLE_RAM_S");
        return seconds{env && *env ? std::max<long long>(1, std::strtoll(env, nullptr, 10)) : 10};
    }();
    auto cutoff = now - (system_pressure ? std::min(idle, idle_ram) : idle);
    if (tour_step != 0) { // FEAT-SGT-392
        cutoff = std::max(cutoff, steady_clock::time_point{steady_clock::duration{tour_step}} - seconds{2});
    }
    std::vector<std::shared_ptr<const void>> retired;
    // FIX-GTS-468: without pressure too, the precompile's pipelines no draw used go once it is
    // done (beyond SHADGT_PRECOMPILE_KEEP); the driver's cache rebuilds one quickly if needed.
    RetireUnclaimedPrewarm(retired);
    if (tour_step != 0) {
        // FEAT-SGT-392: at the preparation tour's step, a build done in the background before it goes
        // at once, not after FIX-SGT-395's idle time: it is installed only when a draw of its key
        // comes again, and the tour's car is gone by then (11,748 stayed after 103 showroom loads,
        // 2026-12-07). Its key is stored once built (FIX-SGT-086); a draw would build it again from
        // the driver's cache.
        const auto step_time = steady_clock::time_point{steady_clock::duration{tour_step}} - seconds{2};
        size_t dropped = 0;
        for (auto it = pending_builds.begin(); it != pending_builds.end();) {
            const auto& build = it->second;
            if (build && !build->preloading && !build->libraries_only && build->required_waiters == 0 &&
                build->queued < step_time && build->done.valid() &&
                build->done.wait_for(seconds{0}) == std::future_status::ready) {
                retired.emplace_back(build);
                it = pending_builds.erase(it);
                ++dropped;
            } else {
                ++it;
            }
        }
        if (dropped != 0) {
            stored_modules_dirty = true; // FIX-SGT-396 then releases the step's store-read modules
            static u64 dropped_total = 0;
            if ((dropped_total += dropped) % 1024 < dropped) {
                LOG_INFO(Render_Vulkan, "FEAT-SGT-392: {} built pipelines no draw took dropped at the tour's "
                         "steps, {} builds pending", dropped_total, pending_builds.size());
            }
        }
    }
    // FIX-SGT-395: finished builds no draw took go once no draw has asked for them for
    // SHADGT_BUILT_UNCLAIMED_S (60; 0 keeps them), or for the RAM time under RAM or commit pressure.
    static const auto built_idle = [] {
        const char* env = std::getenv("SHADGT_BUILT_UNCLAIMED_S");
        return seconds{env && *env ? std::max<long long>(0, std::strtoll(env, nullptr, 10)) : 60};
    }();
    if (built_idle.count() != 0 && PlayBuildMemory()) { // FIX-SGT-404
        const auto unclaimed_idle = system_pressure ? std::min(built_idle, idle_ram) : built_idle;
        const size_t dropped = ExpireUnclaimedBuiltPipelines(
            pending_builds, S().graphics_key, now, duration_cast<milliseconds>(unclaimed_idle),
            retire_batch - std::min(retire_batch, retired.size()),
            [&](const GraphicsPipelineKey& key, const std::shared_ptr<PipelineBuild>& build) {
                NoteReleased(key); // FIX-GTS-498
                retired.emplace_back(build);
            });
        if (dropped != 0) {
            stored_modules_dirty = true;
            static u64 dropped_total = 0;
            if ((dropped_total += dropped) % 1024 < dropped) {
                LOG_INFO(Render_Vulkan, "FIX-SGT-395: {} built pipelines no draw took dropped, {} builds pending",
                         dropped_total, pending_builds.size());
            }
        }
    }
    // FIX-SGT-396: then, in a later pass than any retirement (the stage-library cache keys
    // libraries by module handle: a module is destroyed only once the pipelines built from it are),
    // store-read modules and programs nothing uses any more go back to the stored state. At most
    // every 5 s, after pipelines or builds went. FEAT-SGT-392: during the preparation tour too, whatever
    // FIX-SGT-404 says: its showroom pass held 26,000 programs after 140 loads (about 12 MB a load).
    static steady_clock::time_point stored_released_at{};
    if (stored_modules_dirty && (PlayBuildMemory() || tour_step != 0) && retired.empty() &&
        PipelineRetirementWorker().PendingCount() == 0 &&
        scheduler.PendingOperationCount() == 0 && now - stored_released_at >= seconds{5}) {
        stored_modules_dirty = false;
        stored_released_at = now;
        ReleaseIdleStoredModules();
    }
    // Modules only in a later pass than the last retirement: the cleanup worker is FIFO, so they
    // are destroyed after the pipelines and stage libraries built from them.
    if (retired.empty() && prewarm_settle_queue.empty() && !prewarm_settle_dirty &&
        (!prewarm_loaded.empty() || !prewarm_programs.empty()) &&
        prewarm_reader_done.load(std::memory_order_relaxed) &&
        !PrecompileHoldsGame() &&
        std::ranges::none_of(pending_builds, [](const auto& entry) {
            return entry.second->preloading; // still being built: their modules stay in use
        })) {
        ReleasePrewarmModules();
    }
    if (!under_pressure && tour_step == 0 && retired.empty()) return;
    const auto trim = [&](auto& cache) {
        using Entry = typename std::remove_reference_t<decltype(cache)>::value_type;
        using Key = std::remove_const_t<typename Entry::first_type>;
        // FIX-SGT-192: the least used (sessions, PipelineUses) go first, then the oldest.
        std::vector<std::tuple<u32, steady_clock::time_point, Key>> candidates;
        for (const auto& [key, pipeline] : cache) {
            if (!pipeline || pipeline.use_count() != 1) continue;
            u32 uses = 0;
            if constexpr (std::is_same_v<Key, GraphicsPipelineKey>) {
                if (!pipeline->CanRetire()) continue;
                const u64 hash = std::hash<GraphicsPipelineKey>{}(key);
                // PERF-GT7-810: the race's own stay, unless an allocation is about to fail; one no draw
                // has used goes after the long time, also when RAM is short.
                if (!commit_pressure && race_preload.pinned.contains(hash)) {
                    const auto loaded = pipeline_last_use.find(pipeline.get());
                    if (loaded == pipeline_last_use.end() || loaded->second >= now - idle ||
                        !prewarm_unclaimed.contains(key)) {
                        continue;
                    }
                }
                uses = PipelineUses::Count(hash);
            }
            const auto found = pipeline_last_use.find(pipeline.get());
            if (found != pipeline_last_use.end()) {
                const auto last_use = std::max(found->second, pipeline->LastRetentionUse());
                if (last_use < cutoff) candidates.emplace_back(uses, last_use, key);
            }
        }
        std::sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) {
            return std::get<0>(a) != std::get<0>(b) ? std::get<0>(a) < std::get<0>(b)
                                                    : std::get<1>(a) < std::get<1>(b);
        });
        for (const auto& [uses, used, key] : candidates) {
            if (retired.size() >= retire_batch) break;
            auto it = cache.find(key);
            pipeline_last_use.erase(it->second.get());
            if constexpr (std::is_same_v<Key, GraphicsPipelineKey>) {
                prewarm_unclaimed.erase(key); // FIX-GTS-468
                NoteReleased(key);            // FIX-GTS-498
                race_preload.live.erase(std::hash<GraphicsPipelineKey>{}(key)); // PERF-GT7-810: a later batch loads it again
            }
            retired.emplace_back(std::move(it.value()));
            cache.erase(it);
        }
    };
    if (under_pressure || tour_step != 0) {
        trim(graphics_pipelines);
        // FIX-GTS-521: compute pipelines stay under VRAM pressure. They are few and small, and one
        // retired was built again while its dispatches were skipped (keep going, PERF-GTS-493):
        // GT7's GPU culling then tested against a depth pyramid that was not built, and scenery
        // dropped out while the pressure lasted. Under RAM (or commit, FIX-SGT-275) pressure alone
        // they still go.
        if (system_pressure && !vram_pressure) trim(compute_pipelines);
    }
    if (retired.empty()) return;
    if (under_pressure) stored_modules_dirty = true; // FIX-SGT-396: the trim's pipelines went
    const auto count = retired.size();
    // Includes commands already recorded in the current, not-yet-submitted batch.
    // GPU completion on the scheduler only delivers ownership to a separate worker.
    // Neither recorder nor readback worker executes pipeline destructors.
    deferred_retirements.fetch_add(1, std::memory_order_relaxed); // PERF-GT7-812
    scheduler.DeferOperation([this, retired = std::move(retired)]() mutable {
        for (auto& pipeline : retired) {
            PipelineRetirementWorker().Enqueue([pipeline = std::move(pipeline)] {});
        }
        deferred_retirements.fetch_sub(1, std::memory_order_release);
    });
    if (tour_step != 0 && !under_pressure) { // FEAT-SGT-392
        static u64 tour_retired = 0;
        tour_retired += count;
        if (tour_retired % 2048 < count) {
            LOG_INFO(Render_Vulkan, "FEAT-SGT-392: the tour's steps retired {} pipelines, {} cached",
                     tour_retired, graphics_pipelines.size() + compute_pipelines.size());
        }
    }
    if (!under_pressure) return; // RetireUnclaimedPrewarm logs its own progress
    // FIX-SGT-275: commit left and the destruction backlog (deferred until the GPU is done, then
    // the cleanup worker), so a run shows whether destroying keeps up with retiring.
    LOG_INFO(Render_Vulkan, "Pipeline memory pressure: {} MiB used / {} MiB budget, "
             "{} MiB reserve, {} MiB RAM free{}, {} MiB commit left{}; retired {} unused "
             "pipelines, {} cached, {} stored never drawn; {} deferred, {} awaiting destruction",
             usage_bytes >> 20, budget_bytes >> 20,
             PipelineRetentionReserve(budget_bytes) >> 20, ram_available >> 20,
             ram_pressure ? " (RAM pressure)" : "", commit_available >> 20,
             commit_pressure ? " (commit pressure)" : "", count,
             graphics_pipelines.size() + compute_pipelines.size(), prewarm_unclaimed.size(),
             scheduler.PendingOperationCount(), PipelineRetirementWorker().PendingCount());
}

// FIX-GTS-468: the precompile made a shader module for every stage of every stored pipeline
// (GT Sport: ~1.9 GB of SPIR-V, which the driver copies), where a normal start makes them only
// for the stages its draws use. Once its unused pipelines are retired, a module it made that no
// live pipeline or pending build uses goes back to the stored state; a draw that matches it loads
// it from the store again (PERF-032). Lookup mutex held. The stage-library cache keys libraries by
// module handle, so the modules are destroyed on the FIFO cleanup worker after the pipelines
// (and their libraries) already queued there; a reused handle never finds a living library.
void PipelineCache::ReleasePrewarmModules(bool interim) {
    std::unordered_set<const Shader::Info*> in_use;
    const auto add = [&](const auto& pipeline) {
        if (!pipeline) return;
        // FEAT-SGT-022 step 2: the cache's infos; the draw stages may be a recorder's copies.
        for (const auto* stage : pipeline->CanonicalStages()) {
            if (stage) in_use.insert(stage);
        }
    };
    for (const auto& [key, pipeline] : graphics_pipelines) add(pipeline);
    for (const auto& [key, pipeline] : compute_pipelines) add(pipeline);
    for (const auto& [key, build] : pending_builds) {
        for (const auto* stage : build->canonical) {
            if (stage) in_use.insert(stage);
        }
        for (const auto* stage : build->infos) { // PERF-GT7-812
            if (stage) in_use.insert(stage);
        }
    }
    for (const auto* stage : S().infos) {
        if (stage) in_use.insert(stage);
    }
    in_use.insert(seen_pins.begin(), seen_pins.end()); // FEAT-SGT-080
    std::vector<vk::ShaderModule> doomed;
    std::vector<std::pair<u64, size_t>> kept_modules; // PERF-GT7-812: in use now, looked at again next time
    for (const auto& [pgm_hash, perm_idx] : prewarm_loaded) {
        const auto it = program_cache.find(pgm_hash);
        if (it == program_cache.end() || !it->second) continue;
        auto& program = *it->second;
        if (perm_idx >= program.modules.size()) continue;
        auto& permutation = program.modules[perm_idx];
        if (!permutation.module || permutation.stored || !permutation.info) continue;
        if (in_use.contains(permutation.info.get())) {
            if (interim) kept_modules.emplace_back(pgm_hash, perm_idx);
            continue;
        }
        doomed.push_back(permutation.module);
        permutation.module = nullptr;
        permutation.stored = true;
        program.match_memo.valid = false;
        program.ahead_memo.valid = false;
        program.last_match = program.ahead_last_match = ~size_t{0};
    }
    const size_t made = prewarm_loaded.size();
    prewarm_loaded = std::move(kept_modules); // empty after the last release
    // Programs the precompile listed that no draw has used: no module (above), no metadata in
    // use. Translations find programs by hash, and pipelines destroyed later never read their
    // stage metadata, so a draw that needs one lists it from the store again (GetProgram).
    size_t dropped_programs = 0;
    std::vector<u64> kept_programs;
    for (const u64 pgm_hash : prewarm_programs) {
        const auto it = program_cache.find(pgm_hash);
        if (it == program_cache.end() || !it->second) continue;
        const bool unused = std::ranges::none_of(it->second->modules, [&](const auto& m) {
            return m.module || (m.info && in_use.contains(m.info.get()));
        });
        if (unused) {
            program_cache.erase(it);
            ++dropped_programs;
        } else if (interim) {
            kept_programs.push_back(pgm_hash);
        }
    }
    const size_t listed = prewarm_programs.size();
    prewarm_programs = std::move(kept_programs);
    LOG_INFO(Render_Vulkan, "FIX-GTS-468: released {} of the {} shader modules and {} of the {} "
             "programs the precompile made ({} stages in use)", doomed.size(), made,
             dropped_programs, listed, in_use.size());
    if (doomed.empty()) return;
    const vk::Device device = instance.GetDevice();
    auto destroy = [device, doomed = std::move(doomed)] {
        for (const auto module : doomed) {
            ForgetModuleCode(device, module);
            device.destroyShaderModule(module);
        }
    };
    // The GPU never uses a module; the wait only keeps it behind pipelines that wait themselves. The game
    // submits nothing while the start screen holds it, so a deferred destroy would stay until the end.
    // Those AdoptPrewarmed dropped are already on the same FIFO worker.
    if (interim && deferred_retirements.load(std::memory_order_acquire) == 0) {
        PipelineRetirementWorker().Enqueue(std::move(destroy));
        return;
    }
    scheduler.DeferOperation([destroy = std::move(destroy)]() mutable {
        PipelineRetirementWorker().Enqueue(std::move(destroy));
    });
}

// FIX-SGT-396: as ReleasePrewarmModules, for every module read from the store (a draw that matches
// it reads it again, PERF-032), once the pipelines and builds made from it are gone. Lookup mutex
// held.
void PipelineCache::ReleaseIdleStoredModules() {
    std::unordered_set<const Shader::Info*> in_use;
    const auto add = [&](const auto& pipeline) {
        if (!pipeline) return;
        for (const auto* stage : pipeline->CanonicalStages()) {
            if (stage) in_use.insert(stage);
        }
    };
    for (const auto& [key, pipeline] : graphics_pipelines) add(pipeline);
    for (const auto& [key, pipeline] : compute_pipelines) add(pipeline);
    for (const auto& [key, build] : pending_builds) {
        for (const auto* stage : build->canonical) {
            if (stage) in_use.insert(stage);
        }
        for (const auto* stage : build->infos) {
            if (stage) in_use.insert(stage);
        }
    }
    for (const auto* stage : S().infos) {
        if (stage) in_use.insert(stage);
    }
    in_use.insert(seen_pins.begin(), seen_pins.end()); // FEAT-SGT-080
    std::vector<vk::ShaderModule> doomed;
    for (auto& [pgm_hash, program] : program_cache) {
        if (!program) continue;
        bool changed = false;
        for (auto& permutation : program->modules) {
            if (!permutation.module || !permutation.reloadable || permutation.stored || !permutation.info ||
                in_use.contains(permutation.info.get())) {
                continue;
            }
            doomed.push_back(permutation.module);
            permutation.module = nullptr;
            permutation.stored = true;
            permutation.reloadable = false;
            permutation.inputs.valid = false;
            changed = true;
        }
        if (changed) {
            program->match_memo.valid = false;
            program->ahead_memo.valid = false;
            program->last_match = program->ahead_last_match = ~size_t{0};
        }
    }
    // Then the programs left with nothing but stored translations nothing uses: their metadata too.
    // As the precompile's (ReleasePrewarmModules), a draw that needs one lists it from the store
    // again (GetProgram).
    size_t dropped_programs = 0;
    for (auto it = program_cache.begin(); it != program_cache.end();) {
        const auto& program = it->second;
        const bool idle = program && !program->modules.empty() &&
                          std::ranges::all_of(program->modules, [&](const auto& m) {
                              return !m.module && (!m.info || (m.stored && !in_use.contains(m.info.get())));
                          });
        if (idle) {
            it = program_cache.erase(it);
            ++dropped_programs;
        } else {
            ++it;
        }
    }
    static u64 released_total = 0, dropped_total = 0;
    dropped_total += dropped_programs;
    if (!doomed.empty() && (released_total += doomed.size()) % 4096 < doomed.size()) {
        LOG_INFO(Render_Vulkan, "FIX-SGT-396: unloaded {} store-read shader modules and dropped {} programs "
                 "({} stages in use, {} programs listed)", released_total, dropped_total, in_use.size(),
                 program_cache.size());
    }
    if (doomed.empty()) return;
    const vk::Device device = instance.GetDevice();
    scheduler.DeferOperation([device, doomed = std::move(doomed)]() mutable {
        PipelineRetirementWorker().Enqueue([device, doomed = std::move(doomed)] {
            for (const auto module : doomed) {
                ForgetModuleCode(device, module);
                device.destroyShaderModule(module);
            }
        });
    });
}

// FIX-GTS-468: once the splash precompile is done, its pipelines that no draw has used, beyond
// the first PrecompileKeep() built, are released in batches (lookup mutex held). Each one is in
// the driver's pipeline cache, so a draw that needs it later builds it again from there.
void PipelineCache::RetireUnclaimedPrewarm(std::vector<std::shared_ptr<const void>>& retired) {
    if (prewarm_unclaimed.empty() || !prewarm_reader_done.load(std::memory_order_relaxed) ||
        PrecompileHoldsGame()) {
        return;
    }
    const u64 keep = PrecompileKeep();
    if (prewarm_settle_dirty) {
        prewarm_settle_dirty = false;
        prewarm_settle_queue.clear();
        for (const auto& [key, unclaimed] : prewarm_unclaimed) {
            if (unclaimed.order >= keep && !unclaimed.race) prewarm_settle_queue.push_back(key);
        }
    }
    constexpr size_t batch = 256;
    size_t taken = 0;
    std::vector<GraphicsPipelineKey> busy;
    while (!prewarm_settle_queue.empty() && taken < batch && busy.size() < batch) {
        const GraphicsPipelineKey key = prewarm_settle_queue.back();
        prewarm_settle_queue.pop_back();
        if (!prewarm_unclaimed.contains(key)) continue; // a draw used it meanwhile
        const auto it = graphics_pipelines.find(key);
        if (it == graphics_pipelines.end() || !it->second) {
            prewarm_unclaimed.erase(key);
            continue;
        }
        if (it->second.use_count() != 1 || !it->second->CanRetire()) {
            busy.push_back(key); // in use or still linking: looked at again next time
            continue;
        }
        pipeline_last_use.erase(it->second.get());
        retired.emplace_back(std::move(it.value()));
        graphics_pipelines.erase(it);
        prewarm_unclaimed.erase(key);
        NoteReleased(key); // FIX-GTS-498
        race_preload.live.erase(std::hash<GraphicsPipelineKey>{}(key)); // PERF-GT7-810
        ++taken;
    }
    prewarm_settle_queue.insert(prewarm_settle_queue.begin(), busy.begin(), busy.end());
    if (taken == 0) return;
    prewarm_settled += taken;
    if (prewarm_settle_queue.empty() || prewarm_settled % 2048 < taken) {
        LOG_INFO(Render_Vulkan, "FIX-GTS-468: released {} precompiled pipelines no draw used "
                 "(keeping {}), {} left to release, {} cached", prewarm_settled,
                 prewarm_unclaimed.size() - prewarm_settle_queue.size(),
                 prewarm_settle_queue.size(), graphics_pipelines.size());
    }
}

} // namespace Vulkan
