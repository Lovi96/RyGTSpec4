// PERF-GT7-810: a race's stored pipelines, loaded from the driver's cache while the race loads.
//
// Only SHADGT_PRECOMPILE_KEEP stored pipelines stay in memory after the splash; the others loaded at
// their first draw, 1,000 to 1,800 in a race on a new track, each leaving its draws out for a
// moment. From GAME-002 (6 s or more before the countdown) this thread looks which stored pipelines'
// programs the game has read into its memory (race_programs.h), prepares each pipeline as the splash's precompile does and queues its load on
// workers of its own (BuildQueue::Kind::Preload). They stay until the race's session ends.
//
// Threads: graphics_pipelines, pending_builds, program_cache and the prewarm_ members are touched
// only with lookup_mutex held for writing (the command thread, the recorder, and this thread); this
// thread computes in a KeyScratch of its own, so the draws' scratch isn't touched. The lock is held
// for one pipeline at a time and any drawing thread waiting for it goes first.
#include "video_core/renderer_vulkan/vk_pipeline_cache_internal.h"
#include "video_core/renderer_vulkan/race_preload.h"
#include "video_core/renderer_vulkan/race_programs.h"
#include "video_core/renderer_vulkan/ordered_parallel_read.h"

namespace Vulkan {

bool RytyGt7RaceOnTrack(); // ryty_game_patch.cpp: countdown to finish, the pause menu included

namespace {
u32 EnvU32(const char* name, u32 fallback) {
    const char* env = std::getenv(name);
    return env && *env ? u32(std::strtoul(env, nullptr, 10)) : fallback;
}
double Ms(std::chrono::steady_clock::duration d) {
    return std::chrono::duration<double, std::milli>(d).count();
}
} // namespace

bool PipelineCache::RacePreloadOn() {
    static const bool on = EnvU32("SHADGT_RACE_PRELOAD", 1) != 0;
    return on;
}

void PipelineCache::QueueRacePreload(const std::shared_ptr<PipelineBuild>& build) {
    race_preload.in_flight.fetch_add(1, std::memory_order_relaxed);
    build_workers->PushPreload([this, build] {
        SCOPE_EXIT { race_preload.in_flight.fetch_sub(1, std::memory_order_release); };
        const auto start = std::chrono::steady_clock::now();
        if (!build->started.load()) {
            FinishBuild(*build);
            race_preload.build_us.fetch_add(u64(Ms(std::chrono::steady_clock::now() - start) * 1000.0),
                                            std::memory_order_relaxed);
        }
        // A draw that wanted it first had it built elsewhere (WaitForStored): about a millisecond.
        build->done.wait();
        try {
            std::scoped_lock lk{prewarm_finished_mutex};
            prewarm_finished.push_back(build);
            prewarm_finished_any.store(true, std::memory_order_release);
        } catch (const std::bad_alloc&) {
            // Not adopted: a draw takes it from pending_builds, or ReleaseRacePreload does.
        }
    });
}

void PipelineCache::LoadRaceSet(std::stop_token stop, u64 session, std::span<const u64> wanted,
                                std::chrono::steady_clock::time_point since, std::string_view what) {
    using namespace std::chrono;
    auto& store = Storage::DataBase::Instance();
    auto& race = race_preload;
    const auto over = [&] { return stop.stop_requested() || RacePreload::Over(session); };
    static const u32 most = EnvU32("SHADGT_RACE_PRELOAD_MAX", [] {
        MEMORYSTATUSEX ram{};
        ram.dwLength = sizeof(ram);
        return GlobalMemoryStatusEx(&ram) && ram.ullTotalPhys > (u64{30} << 30) ? 16000u : 12000u;
    }());
    static const u32 width = std::clamp(EnvU32("SHADGT_RACE_PRELOAD_WORKERS",
        std::max(2u, std::thread::hardware_concurrency() / 2)), 1u, 32u);
    static const u32 width_in_play = std::clamp(EnvU32("SHADGT_RACE_PRELOAD_PLAY_WORKERS", 2), 1u, width);
    const auto start = steady_clock::now();

    std::vector<u64> missing;
    size_t in_memory = 0, not_stored = 0, cut = 0;
    {
        std::scoped_lock lk{lookup_mutex};
        for (const u64 hash : wanted) {
            if (race.pinned.contains(hash)) continue; // asked for by an earlier set
            const bool here = race.live.contains(hash);
            if (!here && race.loaded + missing.size() >= most) { // only what is loaded counts
                ++cut;
                continue;
            }
            race.pinned.insert(hash);
            here ? void(++in_memory) : missing.push_back(hash);
        }
    }
    if (cut != 0) {
        LOG_WARNING(Render_Vulkan, "PERF-GT7-810: {}: {} not loaded, the limit of {} is reached", what, cut, most);
    }
    // Written by the command thread's catch-up otherwise; it starts no workers after the splash.
    {
        std::scoped_lock lk{catch_up_mutex};
        if (!build_workers) build_workers = std::make_unique<PipelineBuildWorkers>();
        if (!build_workers->SetPreload(RytyRaceRunning() ? width_in_play : width)) {
            LOG_WARNING(Render_Vulkan, "PERF-GT7-810: no threads for the loads; {} not loaded", missing.size());
            return;
        }
    }

    BoundedReadCache<u64, StoredListing> listing_reads{32_MB, 128};
    BoundedReadCache<u64, std::vector<u32>> binary_reads{32_MB, 256};
    std::atomic<size_t> absent{0};
    // PERF-GT7-902 (SHADGT_RACE_PRELOAD_AHEAD=0: off): the shader modules are made by the readers. Before, the installing thread made them with the
    // lookup lock held, 0.34 ms a pipeline and 2.5 s a race, while the game's drawing threads wanted it: loading took 1.8 s longer.
    static const bool ahead = EnvU32("SHADGT_RACE_PRELOAD_AHEAD", 1) != 0;
    std::mutex made_mutex;
    std::unordered_set<u64> made; // asked for here, once each: a second one would never be taken
    const size_t late_before = race.modules_late;
    const auto prepare = [&](size_t index) -> std::unique_ptr<PrewarmRecord> {
        if (over()) return {};
        auto record = std::make_unique<PrewarmRecord>();
        record->race = true;
        record->name = fmt::format("g_{:#018x}", missing[index]);
        if (!store.Exists(Storage::BlobType::PipelineKey, record->name)) {
            ++absent;
            return {};
        }
        // As PrewarmRead's reader; the same checks follow in InstallPrewarmRecord.
        try {
            Common::RecoverableScope recoverable;
            std::vector<u8> blob;
            store.Load(Storage::BlobType::PipelineKey, record->name, blob);
            const auto& key = record->key;
            if (!LoadStoredGraphicsPipeline(std::move(blob), record->key, record->sdata) ||
                key.stage_hashes[u32(SwStage::Vertex)] == 0) {
                return {};
            }
            if (key.stage_hashes[u32(SwStage::Fragment)] == 0 &&
                !(PrecompileWithoutPixelShaderEnabled() &&
                  StoredBuildIgnoresPixelInfo(record->sdata,
                      key.prim_type == AmdGpu::PrimitiveType::RectList ||
                          key.prim_type == AmdGpu::PrimitiveType::QuadList,
                      key.stage_hashes[u32(SwStage::TessellationControl)] != 0 ||
                          key.stage_hashes[u32(SwStage::TessellationEval)] != 0,
                      instance.IsShaderObjectEnabled() && key.num_samples > 1))) {
                return {};
            }
            for (u32 stage = 0; stage < MaxShaderStages; ++stage) {
                const u64 perm_hash = key.stage_hashes[stage];
                if (perm_hash == 0) continue;
                std::vector<u8> meta;
                store.Load(Storage::BlobType::ShaderMeta, fmt::format("{:#018x}", perm_hash), meta);
                u64 pgm{};
                size_t perm{};
                if (meta.size() < 24 || !PeekShaderMeta(std::move(meta), pgm, perm) ||
                    HashCombine(pgm, perm) != perm_hash) {
                    return {};
                }
                record->pgm[stage] = pgm;
                record->perm[stage] = perm;
                if (std::ranges::none_of(record->listings, [&](const auto& l) { return l->pgm_hash == pgm; })) {
                    record->listings.push_back(listing_reads.Get(pgm, [&] { return ReadStoredListing(pgm); },
                        [](const auto& listing) {
                            size_t bytes = sizeof(listing) + listing.entries.capacity() * sizeof(StoredListing::Entry);
                            for (const auto& entry : listing.entries) bytes += entry.meta.capacity();
                            return bytes;
                        }));
                }
                record->spv[stage] = binary_reads.Get(perm_hash, [&] {
                    std::vector<u32> words;
                    store.Load(Storage::BlobType::ShaderBinary, fmt::format("{:#018x}_{}", pgm, perm), words);
                    if (!IsCompleteSpirv(words)) throw std::runtime_error("incomplete stored SPIR-V");
                    return words;
                }, [](const auto& words) { return sizeof(words) + words.capacity() * sizeof(u32); });
            }
            for (u32 stage = 0; ahead && stage < MaxShaderStages; ++stage) {
                if (!record->spv[stage]) continue;
                {
                    std::scoped_lock lk{made_mutex};
                    if (!made.insert(key.stage_hashes[stage]).second) continue;
                }
                {
                    std::shared_lock lk{lookup_mutex};
                    const auto it = program_cache.find(record->pgm[stage]);
                    if (it != program_cache.end() && (record->perm[stage] >= it->second->modules.size() || !it->second->modules[record->perm[stage]].stored)) {
                        continue; // there already
                    }
                }
                PrefetchStoredModule(record->pgm[stage], record->perm[stage], *record->spv[stage]);
            }
        } catch (const std::exception&) {
            return {};
        }
        return record;
    };

    size_t queued = 0, refused = 0;
    steady_clock::duration held{}, longest{}, slice{};
    bool narrowed = false;
    const auto narrow = [&] { // the countdown: the rest goes on, on few workers
        const bool play = RytyRaceRunning();
        if (play && !narrowed) {
            narrowed = true;
            build_workers->SetPreload(width_in_play);
        }
        return play;
    };
    const auto install = [&](size_t, std::unique_ptr<PrewarmRecord> record) {
        if (over()) return;
        if (!record || race.commit_short.load(std::memory_order_relaxed)) { ++refused; return; }
        const bool play = narrow();
        // Each queued build holds copies of its shader infos: a bounded number of them.
        while (race.in_flight.load(std::memory_order_acquire) >= 512 && !over()) {
            narrow();
            std::this_thread::sleep_for(milliseconds{1});
        }
        // Drawing threads first: none that waits for the lock waits for more than one pipeline.
        const auto turn = steady_clock::now();
        while (lookup_mutex.Contended() && steady_clock::now() - turn < milliseconds{2}) {
            std::this_thread::yield();
        }
        {
            std::scoped_lock lk{lookup_mutex};
            const auto begin = steady_clock::now();
            AdoptPrewarmed();
            InstallPrewarmRecord(*record) ? void(++queued) : void(++refused);
            const auto took = steady_clock::now() - begin;
            held += took;
            slice += took;
            longest = std::max(longest, took);
        }
        if (play && slice >= microseconds{300}) { // InstallPrewarmed's budget, a frame's share
            slice = {};
            std::this_thread::sleep_for(milliseconds{4});
        }
    };
    const u64 build_us = race.build_us.load();
    bool complete = false;
    try {
        complete = OrderedParallelRead(missing.size(), std::clamp(width / 2, 1u, 8u), 64, stop, prepare, install, [] {
            Common::SetCurrentThreadName("shadGT:RaceRead");
            Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
        });
    } catch (const std::exception& e) {
        LOG_WARNING(Render_Vulkan, "PERF-GT7-810: {} stopped: {}", what, e.what());
    }
    const auto installed_at = steady_clock::now();
    while (race.in_flight.load(std::memory_order_acquire) != 0 && !over()) {
        narrow();
        std::this_thread::sleep_for(milliseconds{2});
    }
    {
        std::scoped_lock lk{lookup_mutex};
        AdoptPrewarmed();
    }
    const auto end = steady_clock::now();
    not_stored = absent.load();
    race.loaded += queued;
    race.in_memory += in_memory;
    race.held_ms += Ms(held);
    race.longest_ms = std::max(race.longest_ms, Ms(longest));
    if (queued) race.last = end;
    if (queued < 100) return; // the summary has them
    LOG_WARNING(Render_Vulkan,
                "PERF-GT7-810: {}: {} wanted, {} in memory, {} loaded, {} not in the store, {} refused{}; "
                "{:.0f} ms (queued after {:.0f}), done {:.0f} ms after GAME-002, {}; lookup lock {:.0f} ms, "
                "longest {:.2f}, {} of {} modules made under it; {:.2f} ms a load on {} workers",
                what, wanted.size(), in_memory, queued, not_stored, refused - std::min(refused, not_stored),
                complete && !over() ? "" : " (cut short)", Ms(end - start), Ms(installed_at - start), Ms(end - since),
                RytyRaceRunning() ? "AFTER the race's start" : "before the race's start", Ms(held), Ms(longest), race.modules_late.load() - late_before, made.size(),
                queued ? double(race.build_us.load() - build_us) / 1000.0 / double(queued) : 0.0,
                narrowed ? width_in_play : width);
}

void PipelineCache::ReleaseRacePreload() {
    // The menus are back. Those no draw used go the precompile's way (RetireUnclaimedPrewarm: 256 a
    // pass, destroyed on the cleanup worker, in the driver's cache still); the drawn ones stay as
    // any drawn pipeline does. Their modules go with ReleasePrewarmModules.
    std::vector<std::shared_ptr<const void>> dropped;
    size_t unused = 0;
    auto& race = race_preload;
    {
        std::scoped_lock lk{lookup_mutex};
        AdoptPrewarmed();
        for (auto it = pending_builds.begin(); it != pending_builds.end();) {
            const auto build = it->second;
            if (!build || !build->race || build->required_waiters != 0) {
                ++it;
                continue;
            }
            const bool finished = build->done.wait_for(std::chrono::seconds{0}) == std::future_status::ready;
            if (!finished && !CancelBuild(*build)) {
                ++it;
                continue;
            }
            if (finished && build->pipeline) NoteReleased(it->first);
            dropped.emplace_back(build);
            it = pending_builds.erase(it);
        }
    }
    // Those a worker is loading now finish first (milliseconds): adopted later they'd stay until the
    // next race's end.
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds{2};
    while (race.in_flight.load(std::memory_order_acquire) != 0 && std::chrono::steady_clock::now() < limit) {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    {
        std::scoped_lock lk{lookup_mutex};
        AdoptPrewarmed();
        for (auto it = prewarm_unclaimed.begin(); it != prewarm_unclaimed.end(); ++it) {
            if (!it->second.race) continue;
            it.value().race = false;
            it.value().order = ~u64{0};
            ++unused;
        }
        prewarm_settle_dirty = prewarm_settle_dirty || unused != 0;
        race.pinned.clear();
        race.live.clear();
        prewarm_loaded.insert(prewarm_loaded.end(), race.modules.begin(), race.modules.end());
        prewarm_programs.insert(prewarm_programs.end(), race.programs.begin(), race.programs.end());
        race.modules.clear();
        race.programs.clear();
    }
    const size_t cancelled = dropped.size();
    if (!dropped.empty()) PipelineRetirementWorker().Enqueue([dropped = std::move(dropped)] {});
    LOG_WARNING(Render_Vulkan,
                "PERF-GT7-810: the race is over: {} loaded for it, {} of them never drawn (released), {} not "
                "finished; draws that found a stored pipeline not loaded: {} waited for it ({:.1f} ms in all), {} "
                "left out; a program's stored list not read: {} waited, {} left out",
                std::exchange(race.loaded, 0), unused, cancelled, race.waited.exchange(0),
                double(race.waited_us.exchange(0)) / 1000.0, race.left_out.exchange(0),
                race.lists_waited.exchange(0), race.lists_left_out.exchange(0));
}

// Each stored pipeline's programs, from the store's names and keys: a translation's file name has its program's
// hash and number, a key's blob the hashes of its stages. Under two seconds for 140,000, beside the menus.
static std::vector<RacePreload::Programs::Row> ReadStoredPrograms(const std::stop_token& stop) {
    auto& store = Storage::DataBase::Instance();
    std::unordered_map<u64, u64> program_of; // a stage's hash in a key -> the program's
    for (const auto& [name, time] : store.ListBlobs(Storage::BlobType::ShaderBinary)) {
        char* end = nullptr;
        const u64 program = std::strtoull(name.c_str(), &end, 16);
        if (!end || *end != '_') continue;
        const u64 perm = std::strtoull(end + 1, nullptr, 10);
        program_of.emplace(HashCombine(program, perm), program);
    }
    std::vector<RacePreload::Programs::Row> rows;
    std::vector<u8> blob;
    for (const auto& [name, time] : store.ListBlobs(Storage::BlobType::PipelineKey)) {
        if (stop.stop_requested()) break;
        if (!name.starts_with("g_0x")) continue;
        blob.clear();
        store.Load(Storage::BlobType::PipelineKey, name, blob);
        std::array<u64, RacePreload::Programs::Stages> stages{};
        constexpr size_t At = 8; // after the blob's version
        if (blob.size() < At + sizeof(stages)) continue;
        std::memcpy(stages.data(), blob.data() + At, sizeof(stages));
        RacePreload::Programs::Row row{std::strtoull(name.c_str() + 2, nullptr, 16), {}};
        bool whole = false;
        for (size_t s = 0; s < stages.size(); ++s) {
            if (!stages[s]) continue;
            const auto it = program_of.find(stages[s]);
            whole = it != program_of.end();
            if (!whole) break;
            row.programs[s] = it->second;
        }
        if (whole) rows.push_back(row);
    }
    return rows;
}

void PipelineCache::LogRacePreload(size_t programs, size_t passes, double pass_ms, u64 pass_bytes,
                                   std::chrono::steady_clock::time_point since) {
    size_t wanted = 0;
    {
        std::scoped_lock lk{lookup_mutex};
        wanted = race_preload.pinned.size();
    }
    const auto& race = race_preload; // the preload's thread is idle by now: a few numbers may lag
    LOG_WARNING(Render_Vulkan,
                "PERF-GT7-810: {} stored pipelines have their programs in memory ({} programs): {} were loaded, {} "
                "loaded, the last {:.0f} ms after GAME-002; {} passes over the game's memory, the longest {:.0f} ms for {} "
                "MB; lookup lock held {:.0f} ms, at most {:.2f} at once",
                wanted, programs, race.in_memory, race.loaded, Ms(race.last - since), passes, pass_ms, pass_bytes >> 20,
                race.held_ms, race.longest_ms);
}

void PipelineCache::PreloadRace(std::stop_token stop, u64 session, RacePreload::Programs& programs) {
    using namespace std::chrono;
    static const u32 width = std::clamp(EnvU32("SHADGT_RACE_PRELOAD_SCANNERS", 4), 1u, 16u);
    auto& race = race_preload;
    const auto since = steady_clock::now();
    const auto over = [&] { return stop.stop_requested() || RacePreload::Over(session); };
    {
        std::scoped_lock lk{lookup_mutex};
        race.pinned.clear();
        race.live.clear();
        race.live.reserve(graphics_pipelines.size());
        // Grown once here, not by a rehash in the middle of the loads (18 ms of the lookup lock).
        graphics_pipelines.reserve(graphics_pipelines.size() + 16000);
        prewarm_unclaimed.reserve(prewarm_unclaimed.size() + 16000);
        // The last race's, not released yet: this race's now, released at its end.
        size_t taken_back = 0;
        for (auto it = prewarm_unclaimed.begin(); it != prewarm_unclaimed.end(); ++it) {
            if (it->second.order != ~u64{0}) continue;
            it.value().race = true;
            ++taken_back;
        }
        if (taken_back != 0) {
            prewarm_settle_queue.clear();
            prewarm_settle_dirty = true; // rebuilt without them
            race.modules.insert(race.modules.end(), prewarm_loaded.begin(), prewarm_loaded.end());
            race.programs.insert(race.programs.end(), prewarm_programs.begin(), prewarm_programs.end());
            prewarm_loaded.clear();
            prewarm_programs.clear();
        }
        for (const auto& [key, pipeline] : graphics_pipelines) {
            if (pipeline) race.live.insert(std::hash<GraphicsPipelineKey>{}(key));
        }
    }
    race.in_memory = 0;
    race.held_ms = race.longest_ms = 0.0;
    race.last = since;
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<u64> ready; // under mutex
    bool done = false;      // under mutex
    size_t passes = 0;      // the sweeper's until it is joined
    double pass_ms = 0.0;
    u64 pass_bytes = 0;
    std::jthread sweeper{[&] {
        Common::SetCurrentThreadName("shadGT:RaceSweep");
        programs.Reset();
        const auto [low, high] = Core::RytyMemory::GuestArena();
        steady_clock::time_point started{};
        size_t seen_before = 0;
        u32 quiet = 0;     // passes in a row that found no new program
        bool first = true; // until the session's first race has run
        // The last programs came 5 s after GAME-002, some with the countdown: until 4 s into the race.
        while (!over()) {
            if (started == steady_clock::time_point{} && RytyRaceRunning()) started = steady_clock::now();
            const bool in_race = started != steady_clock::time_point{};
            const bool last = in_race && steady_clock::now() - started > seconds{4};
            const bool early = steady_clock::now() - since < seconds{12};
            const bool settled = !in_race && !early && quiet >= 3; // the page before the race, a replay
            const auto begin = steady_clock::now();
            const u64 bytes = programs.Sweep(low, high, first && !in_race && !settled ? width : 1, [&](u64 key) {
                std::scoped_lock lk{mutex};
                ready.push_back(key);
                cv.notify_one();
            }, over);
            const double took = Ms(steady_clock::now() - begin);
            ++passes;
            if (took > pass_ms) pass_ms = took, pass_bytes = bytes;
            quiet = programs.Seen() == seen_before ? quiet + 1 : 0;
            seen_before = programs.Seen();
            if (last) {
                LogRacePreload(programs.Seen(), passes, pass_ms, pass_bytes, since);
                // Back on the page before the race another car can be chosen: once the race has been left
                // for 3 s (a time trial's lap line is shorter), it is looked for on one thread.
                for (auto left = steady_clock::now(); !over() && steady_clock::now() - left < seconds{3};) {
                    if (RytyGt7RaceOnTrack()) left = steady_clock::now();
                    std::this_thread::sleep_for(milliseconds{100});
                }
                started = {};
                quiet = 0;
                first = false;
                continue;
            }
            const auto pause = early ? milliseconds{50} : settled ? milliseconds{10000} : milliseconds{1000};
            for (auto until = steady_clock::now() + pause; steady_clock::now() < until && !over();) {
                if (started == steady_clock::time_point{} && RytyRaceRunning()) break; // the countdown's pass
                std::this_thread::sleep_for(milliseconds{10});
            }
        }
        std::scoped_lock lk{mutex};
        done = true;
        cv.notify_one();
    }};
    size_t batches = 0;
    while (!over()) {
        std::vector<u64> batch;
        {
            std::unique_lock lk{mutex};
            cv.wait_for(lk, milliseconds{100}, [&] { return !ready.empty() || done; });
            if (ready.empty() && done) break;
            batch.swap(ready);
        }
        if (batch.empty()) continue;
        LoadRaceSet(stop, session, batch, since, fmt::format("batch {}", ++batches));
    }
    sweeper.join();
}

void PipelineCache::RacePreloadThread(std::stop_token stop) {
    Common::SetCurrentThreadName("shadGT:RacePreload");
    // Normal priority: it holds the lookup lock the draws wait for, and must not lose its core there.
    // Its loads and file reads run on threads below normal.
    KeyScratch scratch; // this thread's own (S())
    t_scratch = &scratch;
    SCOPE_EXIT { t_scratch = nullptr; };
    auto& requests = RacePreload::Requests();
    while (!prewarm_reader_done.load() || PrecompileHoldsGame()) { // the splash's work first
        if (stop.stop_requested()) return;
        std::this_thread::sleep_for(std::chrono::milliseconds{100});
    }
    RacePreload::Programs programs;
    if (RacePreloadOn()) {
        const auto start = std::chrono::steady_clock::now();
        programs.Set(ReadStoredPrograms(stop));
        LOG_WARNING(Render_Vulkan, "PERF-GT7-810: the programs of {} stored pipelines read in {:.0f} ms", programs.Count(),
                    Ms(std::chrono::steady_clock::now() - start));
    }
    while (!stop.stop_requested()) {
        RacePreload::Request request;
        {
            std::unique_lock lk{requests.mutex};
            if (!requests.cv.wait(lk, stop, [&] { return !requests.requests.empty(); })) return;
            request = requests.requests.front();
            requests.requests.pop_front();
        }
        if (request.kind == RacePreload::Kind::End) {
            // The same race may come back within a moment (RacePreload::Resume): nothing is released.
            bool again = false;
            {
                std::unique_lock lk{requests.mutex};
                again = requests.cv.wait_for(lk, stop, RacePreload::Resume,
                                             [&] { return (requests.session.load() & 1) != 0; });
            }
            if (!again) ReleaseRacePreload();
            continue;
        }
        // Switched off, only the counts at the race's end.
        if (RacePreload::Over(request.session) || programs.Count() == 0) continue;
        PreloadRace(stop, request.session, programs);
    }
}

// The backstop: a draw whose pipeline the driver's cache has waits for its load (a millisecond or
// two) within ReleasedRebuildWait's limits, also when an earlier draw or the preload queued it.
// It was looked at once, without waiting, and the draw left out. True: built now. Lookup mutex held.
bool PipelineCache::StoredBackstopOn() {
    static const bool on = EnvU32("SHADGT_STORED_BACKSTOP", 1) != 0;
    return on;
}
bool PipelineCache::WaitForStored(const std::shared_ptr<PipelineBuild>& build) {
    using namespace std::chrono;
    if (build->done.wait_for(seconds{0}) == std::future_status::ready) return true;
    if (build->libraries_only || !CacheHas(build->key)) return false;
    if (!StoredBackstopOn()) {
        NoteStoredWait({}, false);
        return false;
    }
    if (!build->started.load(std::memory_order_acquire) && !build->stored_first.exchange(true)) {
        QueueBuild(build, BuildQueue::Kind::Stored); // the job left in its old place does nothing
    }
    if (build->stored_waited_us.load(std::memory_order_relaxed) >= 6000) { // no load takes this long: a compile
        NoteStoredWait({}, false);
        return false;
    }
    const auto start = steady_clock::now();
    const bool built = build->done.wait_for(ReleasedRebuildWait()) == std::future_status::ready;
    const auto took = steady_clock::now() - start;
    NoteRebuildWaited(took);
    build->stored_waited_us.fetch_add(u32(duration_cast<microseconds>(took).count()), std::memory_order_relaxed);
    NoteStoredWait(took, built);
    return built;
}
void PipelineCache::NoteStoredWait(std::chrono::steady_clock::duration took, bool built) {
    using namespace std::chrono;
    if (!RytyGtsInRace()) return; // the menus' aren't a race's
    race_preload.waited_us.fetch_add(u64(duration_cast<microseconds>(took).count()), std::memory_order_relaxed);
    (built ? race_preload.waited : race_preload.left_out).fetch_add(1, std::memory_order_relaxed);
}

} // namespace Vulkan
