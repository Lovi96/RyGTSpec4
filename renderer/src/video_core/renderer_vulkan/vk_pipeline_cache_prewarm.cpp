// REFACTOR-SGT-308: PipelineCache's precompiled pipelines, prewarm and skip reasons, moved from vk_pipeline_cache.cpp.
#include "video_core/renderer_vulkan/vk_pipeline_cache_internal.h"
#include "video_core/renderer_vulkan/precompile_record.h"
#include "ryty_gpu/ryty_vr_focus.h"
#include "ryty_gpu/ryty_vr_probe.h"

namespace Vulkan {


static void ReleasePrecompileHold() {
    SCOPE_EXIT { Common::GuestClock::OpenStartGate(); }; // FIX-SGT-134
    if (g_precompile_hold.exchange(false)) {
        if (g_precompile_hold_clock.exchange(false)) {
            Common::GuestClock::ReleaseHold();
        }
        const s64 since = g_precompile_hold_since_ms.load();
        const s64 now = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        LOG_WARNING(Render_Vulkan, "PERF-102: precompile done after {:.1f} s; the game continues",
                    since ? double(now - since) / 1000.0 : 0.0);
    }
}

// Opt-in for animated menu scenes such as the gift-car roulette. Normal menus retain
// their wait policy because some render into a texture only once.
static bool AsyncMenuPipelines() {
    static const bool enabled = [] {
        const char* env = std::getenv("SHADGT_ASYNC_MENUS");
        const bool on = env && env[0] == '1';
        if (on) {
            LOG_INFO(Render_Vulkan,
                     "GIFT-RECOVERY: animated menus build graphics pipelines asynchronously");
        }
        return on;
    }();
    return enabled;
}

// FIX-SGT-255: the splash precompile built every stored pipeline at every start. Past the first
// PrecompileKeep() a built pipeline is destroyed at once (FIX-GTS-468), so at a start where the
// driver's cache already holds them the work only reads 22,544 stored pipelines and their
// per-pipeline cache files again (GT Sport, RTX 4070, driver 566.36: 18 s on the splash screen,
// 97 s of reader-thread time, 32 compiles). A finished precompile now writes which stored
// pipelines it built, beside the driver cache file (so a new driver, which names a new file,
// starts again); a later start whose fingerprint matches builds the PrecompileKeep() most used
// as before and, of the rest, only what the record doesn't name: new stored pipelines.
//
// The fingerprint: the driver (in the file name and the text), the store's version and switches,
// the SHADGT_ and SHARED_ switches that change how a stored pipeline is built (SwitchesHash,
// PERF-SGT-363), and where the driver's cache lives.
// PERF-SGT-307: not the renderer. Its commit and the file's size and time were in it, so every
// new or swapped renderer built all of GT7's 29,255 stored pipelines again on the splash screen
// (minutes). What a stored pipeline is comes from its stored SPIR-V, whose translations the
// store's version covers (raised when they change), and from its stored key; a renderer that
// builds a known key differently gets that pipeline at its first draw instead, as before
// FIX-SGT-255. RYGTPRECOMPILED2: a record with the renderer in it is another format.
//
// With a cache file per pipeline the folder must still hold at least the files it had; with one
// cache file, the file must have loaded at least the bytes it held, so a lost or rotated file
// (FIX-SGT-010) builds everything.
// Written whole to a temporary and renamed, with a checksum; a record that fails it is ignored.
// FIX-SGT-440: one record per shader store (a tagged or .vN store kept overwriting the main
// store's), written as the builds finish rather than only after all of them. What discards a
// record is then only what changes the pipelines: the driver (a new file), the store's version,
// a counted switch (SwitchesHash), or a driver cache that lost entries.
// SHADGT_PRECOMPILE_ONCE=0: every start builds everything, as before; 1: on AMD too (off there by
// default: unmeasured, and its driver cache did not serve every library from whole binaries,
// PERF-SGT-147).
static constexpr std::string_view PrecompiledMagic = "RYGTPRECOMPILED2";

static bool PrecompileOnceOn(u32 vendor_id) {
    const char* env = std::getenv("SHADGT_PRECOMPILE_ONCE");
    if (env && *env) return env[0] != '0';
    return vendor_id != 0x1002;
}

static std::filesystem::path PrecompiledPath(const std::filesystem::path& driver_cache) {
    if (driver_cache.empty()) return {};
    auto path = driver_cache;
    path.replace_extension(".precompiled");
    return path;
}

// FIX-SGT-440: this store's and fingerprint's own record (PrecompileRecord::StorePath).
static std::filesystem::path StorePrecompiledPath(const std::filesystem::path& driver_cache,
                                                  std::string_view fingerprint) {
    auto& store = Storage::DataBase::Instance();
    return PrecompileRecord::StorePath(
        PrecompiledPath(driver_cache),
        store.IsOpened() ? store.StorePath().filename().string() : std::string{}, fingerprint);
}

// The switches that can change what a stored pipeline is built into (PERF-SGT-363).
static u64 SwitchesHash() {
    std::vector<std::string> switches;
#ifdef _WIN32
    if (wchar_t* block = GetEnvironmentStringsW()) {
        for (const wchar_t* entry = block; *entry; entry += std::wcslen(entry) + 1) {
            std::string text;
            for (const wchar_t* c = entry; *c; ++c) text.push_back(*c < 128 ? char(*c) : '?');
            switches.push_back(std::move(text));
        }
        FreeEnvironmentStringsW(block);
    }
#else
    for (char** entry = environ; entry && *entry; ++entry) switches.emplace_back(*entry);
#endif
    // PERF-SGT-363: only the switches that can change how a stored pipeline is built count, by
    // name after SHADGT_ or SHARED_. Every other one was counted before (PERF-SGT-310 and
    // FIX-SGT-341 left out a list), so a switch with nothing to do with shaders, such as
    // SHADGT_HELD_LABEL_FLUSH=3, built all of GT7's ~75,000 stored pipelines again. In GT7 every
    // old RYGT_ name the launcher or a script sets is also put in as SHADGT_ and SHARED_
    // (SWITCH-001), runtime switches the renderer never reads included, so no list of switches to
    // leave out could be complete.
    // A stored pipeline is built from its stored key and the stored SPIR-V of its stages. A switch
    // belongs here when it can change, for a key of the same name: the SPIR-V the driver is given
    // (translation, the profile and runtime info, SPIR-V patches, which store or stored
    // translation is used), the create info (layouts, descriptors, libraries or whole pipelines,
    // shader objects, features the pipelines use), whether the precompile builds a stored record
    // at all, or how the driver's cache is kept. A switch that only makes draws ask for other
    // keys doesn't: new keys are built as new. When in doubt a switch is listed: a rebuild that
    // wasn't needed is better than a record that skips pipelines built differently now, which
    // then stall their first draws. A new switch of that kind must be added here
    // (renderer/AGENTS.md).
    static constexpr std::string_view counted[]{
        // Translation: profile, runtime info and SPIR-V emit.
        "AMD_BARYCENTRIC_ALL", "AMD_EXPLICIT_VERTEX", "AMD_NAN_RULES",
        "AMD_SINGLE_SAMPLE_BARYCENTRIC", "AMD_VERTEX_ORDER", "BINDLESS_CONSTANTS",
        "BINDLESS_WALK_BRANCH",
        "BRANCH_OFF_DESCRIPTORS",
        "BUFFER_JUNK_FILTER", "DEPTH_CLIP_CONTROL", "DEPTH_MIN_OFFSET", "DIRECT",
        "DIRECT_LOAD_GROUPS", "DISCARD_KILL", "FLOAT64", "FLOAT_ATOMIC_EXACT", "FMASK_KEY",
        "FP32_IMAGE_ATOMICS", "FP64_IMMEDIATES", "FRAGMENT_IN_PLACE", "GARBAGE_VSHARP_PLAIN",
        "HDR_PAPER_WHITE_NITS", "INTERP_BY_ATTRIBUTE", "INVARIANT_POSITION", "JOINED_MAD",
        "LANE_READ_UNBRANCH",
        "LDS_BARRIERS", "LEARNED_DIRECT", "MANUAL_INTERP", "MANUAL_INTERP_ALL", "MED3_NAN",
        "MSAA_ARRAY_SAMPLE", "NAN_TRACE", "NATIVE", "NATIVE_CUBE", "NEO_PIXEL_RATE", "NEO_SAMPLE0",
        "NEO_SDWA_CMP", "NULL_UNKNOWN_BUFFER_FORMAT", "ORDER_COMPACT", "QUAD_CONTROL",
        "RELAXED_FLOAT", "TESSELLATION", "TESS_ATTR_PAD", "TESS_IN_PLACE", "TESS_LDS_EMULATION",
        "TESS_LDS_SPREAD",
        "TESS_OPTIMIZE", // PERF-GT7-750
        "UNNORMALIZED_MIP",
        "VERTEX_IN_PLACE", "VERTEX_ORDER",
        "VR_FOCUS", "VR_PLACES", // GFX-GT7-371 patches the pixel shaders
        "VR_INTERFACE_AA", // FEAT-GT7-730
        "VR_MIRROR_AA", // GFX-GT7-799
        "VR_RAIN_CULL", "VR_RAIN_FINE", "VR_RAIN_FAINT", // PERF-GT7-803
        "VR_EYE_PIXELS", "VR_GLASS", "VR_NOISE", "VR_SHARP_PIXELS", // GFX-GT7-452: the lamp covers' have the sizes in them
        // The shader store and which stored translations are used.
        "GAME", "KEEP_DIRECT_TRANSLATIONS", "RETRANSLATE", "SHADER_STORE", "SHADER_STORE_TAG",
        // Pipeline creation: layouts, libraries or whole pipelines, shader objects, features.
        "AMD_CACHED_FRAGMENT_SETS", "AMD_PIPELINE_POLICY", "AMD_WHOLE_TESSELLATION", "DISABLE_PERF",
        "DYNAMIC_BUFFER_OFFSETS", "GPL", "NEO_COVERAGE_TRUNCATE", "NO_LIBRARIES",
        "NVIDIA_CACHED_FRAGMENT_SETS", "PIPELINE_LTO", "PUSH_DESCRIPTORS", "SAMPLE_LOCATIONS",
        "SAMPLE_LOCATIONS_2X", "SHADER_OBJECT", "SHADER_OBJECT_TESS", "SIMULATE_GPU",
        "SIMULATE_SKIP", "SO_HASH_MASK", "SO_HASH_TERMS", "SO_HASH_VALUE", "SO_INDEPENDENT",
        "SO_LINK", "SO_SKIP", "SO_SKIP_HASHES", "SO_WITHOUT_MAINT11", "WHOLE_GEOMETRY",
        // What the precompile builds.
        "PRECOMPILE_LIBRARIES_ONLY", "PRECOMPILE_NO_PS", "PREWARM_WHOLE_PIPELINES",
        // How the driver's cache is kept.
        "AMD_WHOLE_BINARIES", "DRIVER_CACHE", "PIPELINE_BINARIES",
        "PIPELINE_BINARY_INTERNAL_CACHE", "PIPELINE_CACHE_FILES", "PIPELINE_CACHE_FILES_MB",
        "SO_CACHE"};
    std::erase_if(switches, [](const std::string& s) {
        std::string_view name = std::string_view{s}.substr(0, s.find('='));
        if (!(name.starts_with("SHADGT_") || name.starts_with("SHARED_"))) return true;
        name.remove_prefix(7); // both prefixes are 7 characters
        return std::ranges::find(counted, name) == std::end(counted);
    });
    std::ranges::sort(switches);
    std::string joined;
    for (const auto& s : switches) joined += s + '\n';
    // Which switches count, so a log shows why a start built everything again.
    static std::once_flag logged;
    std::call_once(logged, [&] {
        std::string names;
        for (const auto& s : switches) names += (names.empty() ? "" : ", ") + s;
        LOG_INFO(Render_Vulkan, "PERF-SGT-310: switches in the precompile record: {}",
                 names.empty() ? "none" : names);
    });
    return XXH3_64bits(joined.data(), joined.size());
}

std::string PipelineCache::PrecompiledFingerprint() {
    auto& store = Storage::DataBase::Instance();
    std::string version;
    if (store.IsOpened()) {
        version = store.ReadStoreText("store-version.txt"); // PERF-SGT-443: in its pack
    }
    const auto props = instance.GetPhysicalDevice().getProperties();
    // GFX-GT7-371: count this up when RytyVr::FocusPatch, GlassPatch, EyesPatch, InterfacePatch, RainPatch or TaaPatch (vr_taa.frag) changes what it writes.
    if (RytyVr::FocusWanted()) version += "|vr-places-29";
#ifdef RYGT_VR_DEV
    if (const u64 probe = RytyVr::Probe::Init(instance)) version += fmt::format("|probe2-{:x}", probe); // DIAG-GT7-782
#endif
    const std::string mode = PipelineBinaryStore::StoresEverything(instance)
                                 ? (PipelineCacheFiles::On(instance)
                                        ? fmt::format("files{}", PipelineCacheFiles::KeyVersion)
                                        : "binaries")
                                 : "single";
    // FIX-GT7-897: a new generation of files is built whole, and an earlier one has its own record
    // still. Nothing is added for generation 0, so the records of earlier builds stay valid.
    const u32 generation = PipelineCacheFiles::detail::Generation().load(std::memory_order_relaxed);
    return fmt::format("{:04x}-{:04x}-{:08x}|{:016x}|{:016x}|{}", props.vendorID, props.deviceID,
                       props.driverVersion, XXH3_64bits(version.data(), version.size()),
                       SwitchesHash(), mode) +
           (generation ? fmt::format("-g{}", generation) : std::string{});
}

// How much of the driver's cache is there: per-pipeline files, or the bytes of the one file.
static u64 DriverCacheHolding(const Instance& instance, vk::Device device, vk::PipelineCache cache) {
    if (PipelineCacheFiles::On(instance)) {
        // PERF-SGT-443: in the pack and in files of earlier builds alike.
        return PipelineCacheFiles::detail::CountPipelines(PipelineCacheFiles::detail::Pack(instance),
                                                          PipelineCacheFiles::detail::Folder(instance));
    }
    if (PipelineBinaryStore::StoresEverything(instance)) return 0;
    size_t size = 0;
    return device.getPipelineCacheData(cache, &size, nullptr) == vk::Result::eSuccess ? size : 0;
}

// FIX-SGT-440: the record was written only once every queued build was done. GT7's store reached
// 111,586 stored pipelines with the preparation tour; one session built about 36,000 of them (the
// splash's 900 s hold, then play), the game was closed before the rest, no record was written, and
// every start held the splash for the full 900 s again, never getting further. While a precompile
// runs, a record of the builds that finished is now written every PrecompiledProgressSeconds: a
// pipeline's driver cache file is written when its build finishes (PipelineCacheFiles), so a
// record names nothing the cache lacks, and the next start builds only the rest.
// SHADGT_PRECOMPILE_PROGRESS_S=<seconds> (0: off, the record only after a whole pass, as before).
// FIX-SGT-440 doesn't change the record's format: an earlier record is read as before.
static std::chrono::seconds PrecompiledProgressSeconds() {
    static const std::chrono::seconds interval = [] {
        const char* env = std::getenv("SHADGT_PRECOMPILE_PROGRESS_S");
        return std::chrono::seconds{env && *env ? std::strtoul(env, nullptr, 10) : 30ul};
    }();
    return interval;
}

// Only where every pipeline is stored on its own as its build finishes (a driver cache file each,
// or the binary store): one driver cache file is saved later, so a game closed before then would
// leave a record naming pipelines the cache lacks.
static bool PrecompiledProgressOn(const Instance& instance) {
    return PrecompiledProgressSeconds().count() != 0 &&
           PipelineBinaryStore::StoresEverything(instance);
}

void PipelineCache::LoadPrecompiled() {
    precompiled_on = PrecompileOnceOn(instance.GetVendorID()) &&
                     !std::getenv("SHADGT_PREWARM_LIMIT") && !driver_cache_path.empty() &&
                     !rejected_driver_cache.load();
    if (!precompiled_on) return;
    // FIX-SGT-440: where it is and what it must match, fixed for this start (the saver writes later).
    precompiled_fingerprint = PrecompiledFingerprint();
    precompiled_path = StorePrecompiledPath(driver_cache_path, precompiled_fingerprint);
    // FIX-SGT-440: this store's record; before its first one, the record all stores shared (its
    // fingerprint, store version and switches included, still has to match).
    const auto& path = precompiled_path;
    std::ifstream in{path, std::ios::binary};
    if (!in) {
        const auto shared = PrecompiledPath(driver_cache_path);
        in = std::ifstream{shared, std::ios::binary};
        if (!in) {
            LOG_WARNING(Render_Vulkan, "FIX-SGT-255: no precompile record yet ({}): every stored "
                                       "pipeline is built", path.filename().string());
            SetPrecompileReason("First start with this version, graphics driver or these settings: all shaders are checked or built once");
            return;
        }
        LOG_WARNING(Render_Vulkan, "FIX-SGT-440: no record of this store's own yet; the one before "
                                   "records were kept per store ({}) is read", shared.filename().string());
    }
    const std::string text{std::istreambuf_iterator<char>{in}, {}};
    auto record = PrecompileRecord::Decode(text);
    if (!record) {
        LOG_WARNING(Render_Vulkan, "FIX-SGT-255: precompile record unreadable; every stored "
                                   "pipeline is built");
        SetPrecompileReason("The list of the shaders already built is damaged: all are built once more");
        return;
    }
    const u64 now_holding = DriverCacheHolding(instance, instance.GetDevice(), *pipeline_cache);
    if (const char* why = PrecompileRecord::Rejection(*record, PrecompiledMagic,
                                                      precompiled_fingerprint, now_holding)) {
        LOG_WARNING(Render_Vulkan, "FIX-SGT-255: precompile record not used ({}; cache {} of {}); "
                                   "every stored pipeline is built", why, now_holding, record->holding);
        SetPrecompileReason(record->fingerprint == precompiled_fingerprint
                                ? "Stored shaders were lost: all are built once more"
                                : "The graphics driver or the settings changed: all shaders are built once");
        return;
    }
    SetPrecompileReason("Shaders that are new or not built yet are built once");
    std::scoped_lock lk{precompiled_mutex};
    precompiled.reserve(record->names.size());
    precompiled.insert(record->names.begin(), record->names.end());
    // FIX-SGT-440: built at an earlier start, so in every partial record of this one.
    if (PrecompiledProgressOn(instance)) {
        precompiled_built.insert(precompiled_built.end(),
                                 std::make_move_iterator(record->names.begin()),
                                 std::make_move_iterator(record->names.end()));
    }
    LOG_WARNING(Render_Vulkan, "FIX-SGT-255: precompile record: {} stored pipelines already in the "
                               "driver's cache (cache {} of {})", precompiled.size(), now_holding,
                               record->holding);
}

// FIX-SGT-440: written whole to a temporary and renamed; the final record and the partial ones
// (PrecompiledProgressSaver) take turns.
bool PipelineCache::WritePrecompiled(const std::unordered_set<std::string>& names, bool partial) {
    std::scoped_lock write_lock{precompiled_write_mutex};
    if (partial && precompiled_saved.load()) return false; // the whole pass's record is written
    if (precompiled_path.empty()) return false;
    const auto start = std::chrono::steady_clock::now();
    const std::string body = PrecompileRecord::Encode(
        PrecompiledMagic, precompiled_fingerprint,
        DriverCacheHolding(instance, instance.GetDevice(), *pipeline_cache), names);
    const auto& path = precompiled_path; // FIX-SGT-440
    auto temp = path;
    temp += ".tmp";
    {
        std::ofstream out{temp, std::ios::binary | std::ios::trunc};
        out.write(body.data(), std::streamsize(body.size()));
        out.flush();
        if (!out) {
            LOG_WARNING(Render_Vulkan, "FIX-SGT-255: precompile record not written ({})", temp.string());
            return false;
        }
    }
    std::error_code ec;
    std::filesystem::rename(temp, path, ec);
    if (ec) {
        std::filesystem::remove(temp, ec);
        LOG_WARNING(Render_Vulkan, "FIX-SGT-255: precompile record not written: {}", ec.message());
        return false;
    }
    LOG_WARNING(Render_Vulkan, "FIX-SGT-255: precompile record written{}: {} stored pipelines in {:.0f} ms",
                partial ? " (FIX-SGT-440: the builds finished so far)" : "", names.size(),
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    return true;
}

void PipelineCache::SavePrecompiled() {
    if (!precompiled_on || !precompiled_save || precompiled_saved.exchange(true)) return;
    // After a whole pass: every stored pipeline it queued, as before FIX-SGT-440 (one a draw took,
    // or one that failed, isn't built again at every splash).
    std::unordered_set<std::string> names;
    {
        std::scoped_lock lk{precompiled_mutex};
        names = precompiled;
    }
    WritePrecompiled(names, false);
}

void PipelineCache::PrecompiledProgressSaver(std::stop_token stop) {
    Common::SetCurrentThreadName("shadGT:PrecompileRecord");
    Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
    if (!PrecompiledProgressOn(instance)) return;
    const auto interval = PrecompiledProgressSeconds();
    std::unordered_set<std::string> built; // this thread's own: the lock is held only to swap
    size_t written = 0;
    auto next = std::chrono::steady_clock::now() + interval;
    while (!stop.stop_requested() && !precompiled_saved.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds{250});
        if (std::chrono::steady_clock::now() < next) continue;
        next = std::chrono::steady_clock::now() + interval;
        if (!precompiled_loaded.load()) continue; // the reader hasn't read the record yet
        if (!precompiled_on) return;
        std::vector<std::string> finished;
        {
            std::scoped_lock lk{precompiled_mutex};
            finished.swap(precompiled_built);
        }
        built.insert(std::make_move_iterator(finished.begin()),
                     std::make_move_iterator(finished.end()));
        if (built.size() == written) continue;
        if (stop.stop_requested() || precompiled_saved.load()) return;
        if (WritePrecompiled(built, true)) written = built.size();
    }
}

void PipelineCache::PrewarmRead(std::stop_token stop) {
    Common::SetCurrentThreadName("shadGT:PrewarmRead");
    Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
#ifdef RYTY_GPU
    TakePrecompileHold(true); // PERF-102 (with FIX-SGT-134, already taken by the constructor)
    // FIX-SGT-134: stopped before it is done (the renderer closes), the game is let go.
    SCOPE_EXIT {
        if (stop.stop_requested()) ReleasePrecompileHold();
    };
#endif
    auto& store = Storage::DataBase::Instance();
    RebuildFromPrograms(); // PB-1
    // The profile file is written only when missing (by the removed precompile), so it can be
    // older than most entries: GT Sport's is from October 6, the store's entries from October 6
    // to 9. A draw's first use loads the same stored SPIR-V without checking it (PERF-032), so
    // a background build makes the pipeline that draw would make; differences are only logged.
    std::vector<u8> stored_profile;
    if (store.Exists(Storage::BlobType::ShaderProfile, "profile")) {
        store.Load(Storage::BlobType::ShaderProfile, "profile", stored_profile);
    }
    if (!stored_profile.empty()) {
        std::string differences;
        const auto* current = reinterpret_cast<const u8*>(&profile);
        for (size_t i = 0; i < std::min(stored_profile.size(), sizeof(profile)); ++i) {
            if (stored_profile[i] != current[i]) {
                differences += fmt::format(" [{}] {:#x}->{:#x}", i, stored_profile[i], current[i]);
            }
        }
        if (!differences.empty() || stored_profile.size() != sizeof(profile)) {
            LOG_WARNING(Render_Vulkan,
                        "PERF-038: the store's profile file ({} bytes) differs from this "
                        "profile ({} bytes):{}",
                        stored_profile.size(), sizeof(profile), differences);
        }
    }
    // FEAT-GTS-469: with the manifest pre-translation on, its translations are made first (the
    // game waits on the splash screen for both): a stored pipeline whose shaders it translates
    // is then built here instead of being skipped for missing SPIR-V. Translation alone can't
    // compile anything: the driver compiles pipelines, which need a draw's state (stored keys).
    if (g_pretranslate_pending.load()) {
        LOG_WARNING(Render_Vulkan, "FEAT-GTS-469: the precompile waits for the manifest pre-translation");
        while (g_pretranslate_pending.load() && !stop.stop_requested()) {
            std::this_thread::sleep_for(std::chrono::milliseconds{20});
        }
        if (stop.stop_requested()) return;
    }
    ImportForeignPipelines(stop); // FEAT-GTS-470, after the translations it maps to
    if (stop.stop_requested()) return;
    auto keys = store.ListBlobs(Storage::BlobType::PipelineKey);
    std::erase_if(keys, [](const auto& key) { return !key.first.starts_with("g_"); });
    // FIX-SGT-192: most used first (sessions that used it, PipelineUses), then most recently
    // used: a pipeline's key is stored again each session that uses it. The keep after the
    // precompile (PrecompileKeep) holds the first ones built, so the ones played most.
    {
        std::unordered_map<std::string, u32> uses;
        uses.reserve(keys.size());
        for (const auto& [name, time] : keys) {
            uses.emplace(name, PipelineUses::Count(std::strtoull(name.c_str() + 2, nullptr, 16)));
        }
        std::ranges::sort(keys, [&uses](const auto& a, const auto& b) {
            const u32 ua = uses[a.first], ub = uses[b.first];
            return ua != ub ? ua > ub : a.second > b.second;
        });
        const size_t counted = std::ranges::count_if(uses, [](const auto& u) { return u.second; });
        LOG_WARNING(Render_Vulkan,
                    "FIX-SGT-192: stored pipelines built most used first: {} of {} used in an "
                    "earlier session, the first has {} sessions",
                    counted, keys.size(), keys.empty() ? 0u : uses[keys.front().first]);
    }
    if (const char* limit = std::getenv("SHADGT_PREWARM_LIMIT"); limit && *limit) {
        keys.resize(std::min<size_t>(keys.size(), std::strtoull(limit, nullptr, 10)));
    }
    // FIX-SGT-255: the most used PrecompileKeep() as before (they stay built for the first
    // draws), and of the rest only those no finished precompile built with this fingerprint.
    LoadPrecompiled();
    precompiled_loaded = true; // FIX-SGT-440: PrecompiledProgressSaver may write from now on
    if (precompiled_on) {
        std::unordered_set<std::string> known;
        {
            std::scoped_lock lk{precompiled_mutex};
            known.swap(precompiled);
        }
        const size_t listed = keys.size();
        const u64 keep = PrecompileKeep();
        // PERF-GT7-806
        static const bool stored_lane = [] {
            const char* env = std::getenv("SHADGT_STORED_LANE");
            return !(env && env[0] == '0');
        }();
        if (stored_lane) {
            stored_known.reserve(known.size());
            for (const auto& name : known) { // "g_0x<hash>"
                if (name.size() > 4) stored_known.insert(std::strtoull(name.c_str() + 4, nullptr, 16));
            }
            stored_known_ready.store(true, std::memory_order_release);
        }
        std::vector<std::string> still_known;
        size_t index = 0;
        std::erase_if(keys, [&](const auto& key) {
            const bool skip = index++ >= keep && known.contains(key.first);
            if (skip) still_known.push_back(key.first);
            return skip;
        });
        {
            std::scoped_lock lk{precompiled_mutex};
            precompiled.insert(still_known.begin(), still_known.end());
        }
        if (!known.empty()) {
            LOG_WARNING(Render_Vulkan,
                        "FIX-SGT-255: building {} of {} stored pipelines: the {} most used and {} "
                        "new; {} are in the driver's cache from an earlier precompile",
                        keys.size(), listed, std::min<u64>(keep, listed),
                        keys.size() - std::min<u64>(keep, keys.size()), still_known.size());
        }
    }
#ifndef NDEBUG
    prewarm_total = keys.size();
#endif
    g_precompile_total = keys.size(); // PERF-098
    g_precompile_done = 0;
    LOG_WARNING(Render_Vulkan, "PERF-038: building {} stored pipelines in the background",
                keys.size());
    const auto read_start = std::chrono::steady_clock::now();
    // miniz uses one mutable archive cursor. Independent files can be read in parallel.
    const unsigned readers = EmulatorSettings.IsPipelineCacheArchived() ? 1u :
        CompilerWorkerBudget::StartupPipelineWorkers(std::thread::hardware_concurrency());
    const size_t window = std::max<size_t>(32, size_t{readers} * 2);
    LOG_INFO(Render_Vulkan, "PRECOMPILE-READ: {} file readers, {}-record window", readers, window);
    u64 skipped = 0;
    // Many pipeline keys reference the same stages. Share immutable reads within
    // this startup, including concurrent requests, with bounded cache retention.
    BoundedReadCache<u64, StoredListing> listing_reads{32_MB, 128};
    BoundedReadCache<u64, std::vector<u32>> binary_reads{32_MB, 256};
    struct MetaIdentity { bool valid{}; u64 pgm{}; size_t perm{}; };
    BoundedReadCache<u64, MetaIdentity> meta_reads{128_KB, 2048};
    const bool complete = OrderedParallelRead(keys.size(), readers, window, stop,
      [&](size_t index) {
        const auto& name = keys[index].first;
        auto record = std::make_unique<PrewarmRecord>();
        record->name = name; // FIX-SGT-440
        bool valid = false;
        try {
            Common::RecoverableScope recoverable;
            std::vector<u8> blob;
            store.Load(Storage::BlobType::PipelineKey, name, blob);
            valid = LoadStoredGraphicsPipeline(std::move(blob), record->key, record->sdata);
            // Only pipelines whose every stage input is stored (see InstallPrewarmRecord), so
            // without a pixel shader only those that read nothing of that stage (FIX-SGT-116).
            valid = valid && record->key.stage_hashes[u32(SwStage::Vertex)] != 0 &&
                    (record->key.stage_hashes[u32(SwStage::Fragment)] != 0 ||
                     (PrecompileWithoutPixelShaderEnabled() &&
                      StoredBuildIgnoresPixelInfo(
                          record->sdata,
                          record->key.prim_type == AmdGpu::PrimitiveType::RectList ||
                              record->key.prim_type == AmdGpu::PrimitiveType::QuadList,
                          record->key.stage_hashes[u32(SwStage::TessellationControl)] != 0 ||
                              record->key.stage_hashes[u32(SwStage::TessellationEval)] != 0,
                          instance.IsShaderObjectEnabled() && record->key.num_samples > 1)));
            for (u32 stage = 0; valid && stage < MaxShaderStages; ++stage) {
                const u64 perm_hash = record->key.stage_hashes[stage];
                if (perm_hash == 0) {
                    continue;
                }
                // Only the program hash and index: the full decode is the GPU thread's
                // (ApplyStoredListing), as it registers SRT walker code.
                const auto identity = meta_reads.Get(perm_hash, [&] {
                    std::vector<u8> blob;
                    store.Load(Storage::BlobType::ShaderMeta, fmt::format("{:#018x}", perm_hash), blob);
                    MetaIdentity value;
                    value.valid = blob.size() >= 24 &&
                        PeekShaderMeta(std::move(blob), value.pgm, value.perm) &&
                        HashCombine(value.pgm, value.perm) == perm_hash;
                    if (!value.valid) throw std::runtime_error("incomplete stored shader identity");
                    return value;
                }, [](const auto&) { return sizeof(MetaIdentity); });
                if (!identity->valid) {
                    valid = false;
                    break;
                }
                const auto pgm_hash = identity->pgm;
                const auto perm_idx = identity->perm;
                record->pgm[stage] = pgm_hash;
                record->perm[stage] = perm_idx;
                if (std::ranges::none_of(record->listings, [pgm_hash](const auto& listing) {
                        return listing->pgm_hash == pgm_hash;
                    })) {
                    record->listings.push_back(listing_reads.Get(pgm_hash,
                        [&] { return ReadStoredListing(pgm_hash); }, [](const auto& listing) {
                            size_t bytes = sizeof(listing) + listing.entries.capacity() * sizeof(StoredListing::Entry);
                            for (const auto& entry : listing.entries) bytes += entry.meta.capacity();
                            return bytes;
                        }));
                }
                record->spv[stage] = binary_reads.Get(perm_hash, [&] {
                    std::vector<u32> words;
                    store.Load(Storage::BlobType::ShaderBinary,
                               fmt::format("{:#018x}_{}", pgm_hash, perm_idx), words);
                    // A repair write can still be queued. Do not memoize a
                    // transient missing/partial file for the rest of startup.
                    if (!IsCompleteSpirv(words)) throw std::runtime_error("incomplete stored SPIR-V");
                    return words;
                }, [](const auto& words) { return sizeof(words) + words.capacity() * sizeof(u32); });
            }
        } catch (const std::exception&) {
            // RecoverableFailure, or a corrupt entry (std::bitset rejects bad text).
            valid = false;
        }
        if (!valid) return std::unique_ptr<PrewarmRecord>{};
        return record;
      }, [&](size_t index, std::unique_ptr<PrewarmRecord> record) {
#ifndef NDEBUG
        ++prewarm_read;
#endif
        if (!record) { ++skipped; ++g_precompile_done; return; }
        if (precompiled_on) { // FIX-SGT-255: queued for its build
            std::scoped_lock plk{precompiled_mutex};
            precompiled.insert(keys[index].first);
        }
        std::unique_lock lk{prewarm_mutex};
        prewarm_cv.wait(lk, stop, [this] { return prewarm_records.size() < 32; });
        if (stop.stop_requested()) return;
        prewarm_records.push_back(std::move(record));
        ++prewarm_queued;
      }, [] {
        Common::SetCurrentThreadName("shadGT:PrewarmLoad");
        Common::AllowAllCores();
        Common::SetCurrentThreadPriority(Common::ThreadPriority::Normal);
      });
    if (!complete || stop.stop_requested()) return;
    LOG_INFO(Render_Vulkan, "PRECOMPILE-READ: {} records prepared in {:.3f} s", keys.size(),
        std::chrono::duration<double>(std::chrono::steady_clock::now() - read_start).count());
    LOG_WARNING(Render_Vulkan,
                "PERF-038: reader done: {} stored pipelines read, {} skipped (other key version, "
                "missing stages or files)",
                keys.size(), skipped);
    precompiled_save = true; // FIX-SGT-255: written once the builds are done (IdlePrewarm)
    prewarm_reader_done = true;
    if (keys.empty()) {
        ReleasePrecompileHold(); // nothing stored yet (first start)
    }
}

// FIX-SGT-440: no stored pipeline built for this long (none read, translated or compiled) and the
// game is let go: a stuck build can't keep the splash up for good. SHADGT_PRECOMPILE_STALL_S;
// 0: never.
static std::chrono::seconds PrecompileStallLimit() {
    static const std::chrono::seconds limit = [] {
        const char* env = std::getenv("SHADGT_PRECOMPILE_STALL_S");
        return std::chrono::seconds{env && *env ? std::strtoul(env, nullptr, 10) : 300ul};
    }();
    return limit;
}

void PipelineCache::IdlePrewarm(bool splash) {
    if (!prewarm_enabled) {
        ReleasePrecompileHold();
        return;
    }
    if (DiagPrecompile()) {
        using namespace std::chrono;
        static auto window = steady_clock::now();
        static u64 samples = 0, in_flight_sum = 0, built_at = 0, build_us_at = 0, installed_at = 0,
                   install_us_at = 0;
        static u32 in_flight_max = 0;
        const u32 now_in_flight = g_diag_in_flight.load();
        ++samples;
        in_flight_sum += now_in_flight;
        in_flight_max = std::max(in_flight_max, now_in_flight);
        const auto now = steady_clock::now();
        if (now - window >= seconds{5}) {
            const double wall_us = double(duration_cast<microseconds>(now - window).count());
            const u64 built = g_diag_built.load(), build_us = g_diag_build_us.load();
            const u64 installed = g_diag_installed.load(), install_us = g_diag_install_us.load();
            const u64 d_built = built - built_at;
            LOG_WARNING(Render_Vulkan, "PRECOMPILE-DIAG: {:.1f} s: {} built ({:.1f}/s), {:.0f} ms "
                        "each, parallelism {:.1f}; in flight avg {:.1f} max {}; {} installed by the "
                        "command thread ({:.0f}% of its time), {} waiting to install",
                        wall_us / 1e6, d_built, d_built / (wall_us / 1e6),
                        d_built ? double(build_us - build_us_at) / 1000.0 / double(d_built) : 0.0,
                        double(build_us - build_us_at) / wall_us,
                        samples ? double(in_flight_sum) / double(samples) : 0.0, in_flight_max,
                        installed - installed_at, 100.0 * double(install_us - install_us_at) / wall_us,
                        prewarm_queued.load());
            window = now;
            samples = in_flight_sum = 0;
            in_flight_max = 0;
            built_at = built;
            build_us_at = build_us;
            installed_at = installed;
            install_us_at = install_us;
        }
    }
    // PERF-102: released once every stored pipeline is built. FIX-SGT-440: no longer after 900 s
    // at most: GT7's store reached 111,586 stored pipelines with the preparation tour, about 36,000
    // were built in 900 s and the game then built the rest while it ran, stalling its first draws.
    // The splash now waits for all of them (Common::GuestClock::PrecompileHoldMax, which
    // SHADGT_PRECOMPILE_HOLD_MAX_S sets, can still end it), unless nothing moves for
    // PrecompileStallLimit.
    if (PrecompileHoldsGame()) {
        using namespace std::chrono;
        static const auto first_call = steady_clock::now();
        static auto last_progress = first_call;
        static u64 progress_at = ~u64{0};
        const auto now = steady_clock::now();
        const auto progress = GetPrecompileProgress();
        const u64 progress_now = g_precompile_done.load(std::memory_order_relaxed) +
                                 (g_precompile_total.load(std::memory_order_relaxed) << 32);
        if (progress_now != progress_at || g_pretranslate_pending.load()) {
            progress_at = progress_now;
            last_progress = now;
        }
        const auto hold_max = Common::GuestClock::PrecompileHoldMax();
        const auto stall = PrecompileStallLimit();
        if (prewarm_reader_done && !progress.active) {
            ReleasePrecompileHold();
        } else if (hold_max.count() != 0 && now - first_call > hold_max) {
            LOG_WARNING(Render_Vulkan, "FIX-SGT-440: the splash lets the game go after {} s "
                        "(SHADGT_PRECOMPILE_HOLD_MAX_S) with {} of {} stored pipelines built",
                        hold_max.count(), progress.done, progress.total);
            ReleasePrecompileHold();
        } else if (stall.count() != 0 && now - last_progress > stall) {
            LOG_WARNING(Render_Vulkan, "FIX-SGT-440: no stored pipeline built for {} s; the splash "
                        "lets the game go with {} of {} built (SHADGT_PRECOMPILE_STALL_S)",
                        stall.count(), progress.done, progress.total);
            ReleasePrecompileHold();
        }
    }
    if (build_workers) {
        build_workers->SetBoost(splash);
    } else if (splash) {
        build_workers = std::make_unique<PipelineBuildWorkers>();
        build_workers->SetBoost(true);
    }
    std::scoped_lock lk{lookup_mutex};
    InstallPrewarmed(splash);
    // PERF-GT7-812: a whole pass made the modules and metadata of every stored pipeline and gave them back
    // only after the splash: 23 GB for 150,000 pipelines (GT7). Now every few seconds
    // those no pipeline and no queued build uses go; one that is needed again is read again.
    static const bool free_during = [] {
        const char* env = std::getenv("SHADGT_PRECOMPILE_FREE");
        return !(env && env[0] == '0');
    }();
    if (free_during && splash && PrecompileHoldsGame() && prewarm_loaded.size() >= 6000) {
        static std::chrono::steady_clock::time_point freed_at{};
        if (const auto now = std::chrono::steady_clock::now(); now - freed_at >= std::chrono::seconds{3}) {
            freed_at = now;
            ReleasePrewarmModules(true);
        }
    }
}

// FEAT-GTS-470 (opt-in, SHADGT_PRECOMPILE_LIBRARIES_ONLY=1): past the pipelines the precompile
// keeps (SHADGT_PRECOMPILE_KEEP), compile only their stage libraries and skip the link. Radeon
// 610M, 3,000 pipelines: splash 414 -> 142 s, but play built 487 pipelines at 871 ms each
// (longest 4.2 s) against 294 at 221 ms (1.5 s): AMD's driver cache keeps linked pipelines, so a
// link at the splash makes the game's one cheap. Off by default: hitches in play cost more than
// a first splash.
bool PipelineCache::PrecompileLibrariesOnly() const {
    static const int forced = [] {
        const char* env = std::getenv("SHADGT_PRECOMPILE_LIBRARIES_ONLY");
        return env && *env ? (env[0] == '0' ? 0 : 1) : -1;
    }();
    const bool libraries =
        SharedPipelineLibrariesEnabled(instance.IsGraphicsPipelineLibrarySupported(), instance.IsWholePrewarm(), true);
    return libraries && forced == 1;
}

void PipelineCache::AdoptPrewarmed() {
    if (!prewarm_finished_any.load(std::memory_order_acquire)) {
        return;
    }
    std::vector<std::weak_ptr<PipelineBuild>> finished;
    {
        std::scoped_lock lk{prewarm_finished_mutex};
        finished.swap(prewarm_finished);
        prewarm_finished_any.store(false, std::memory_order_relaxed);
    }
    const auto now = std::chrono::steady_clock::now();
    size_t adopted = 0;
    std::vector<std::shared_ptr<const void>> dropped;
    std::vector<std::string> built_names; // FIX-SGT-440
    SCOPE_EXIT {
        if (!built_names.empty()) {
            std::scoped_lock lk{precompiled_mutex};
            precompiled_built.insert(precompiled_built.end(),
                                     std::make_move_iterator(built_names.begin()),
                                     std::make_move_iterator(built_names.end()));
        }
    };
    for (const auto& weak : finished) {
        const auto build = weak.lock();
        if (!build) {
            continue; // a draw took it already
        }
        const auto pending = pending_builds.find(build->key);
        if (pending == pending_builds.end() || pending->second != build) {
            continue; // taken, cancelled or replaced by a draw's own build
        }
        if (build->done.wait_for(std::chrono::seconds{0}) != std::future_status::ready) {
            continue; // a draw claimed it unstarted and builds it itself
        }
        try {
            build->done.get();
        } catch (const std::exception&) {
            pending_builds.erase(pending); // a draw builds it again the usual way
            continue;
        }
        if (!build->pipeline) {
            pending_builds.erase(pending);
            continue;
        }
        // FIX-SGT-440: built, so its driver cache entry is written; a partial record names it.
        if (!build->libraries_only && !build->stored_name.empty()) {
            built_names.push_back(std::move(build->stored_name));
        }
        if (build->race) { // PERF-GT7-810: kept for the race, whatever PrecompileKeep says
            const auto [at, added] = graphics_pipelines.try_emplace(build->key);
            if (added || !at->second) {
                at.value() = std::move(build->pipeline);
                pipeline_last_use[at->second.get()] = now;
                prewarm_unclaimed.insert_or_assign(build->key, PrewarmUnclaimed{build->sdata, 0, true});
            }
            pending_builds.erase(pending);
            continue;
        }
        if (build->libraries_only ||
            (prewarm_adopted >= PrecompileKeep() && !graphics_pipelines.contains(build->key))) {
            prewarm_adopted += build->libraries_only ? 0 : 1;
            NoteReleased(build->key); // FIX-GTS-498
            dropped.emplace_back(std::shared_ptr<GraphicsPipeline>(std::move(build->pipeline)));
            pending_builds.erase(pending);
            ++adopted;
            continue;
        }
        const auto [it, is_new] = graphics_pipelines.try_emplace(build->key);
        if (!is_new && it->second) {
            pending_builds.erase(pending); // built meanwhile by a draw
            continue;
        }
        it.value() = std::move(build->pipeline);
        pipeline_last_use[it->second.get()] = now;
        prewarm_unclaimed.insert_or_assign(build->key, PrewarmUnclaimed{build->sdata, prewarm_adopted++});
        prewarm_settle_dirty = true;
        pending_builds.erase(pending);
        ++adopted;
    }
    if (!dropped.empty()) {
        // Never bound in a command buffer: no GPU work to wait for. The FIFO cleanup worker
        // destroys them (and their stage libraries) before any module ReleasePrewarmModules queues.
        prewarm_dropped += dropped.size();
        PipelineRetirementWorker().Enqueue([dropped = std::move(dropped)] {});
    }
    if (adopted != 0) {
        static std::atomic<u64> total{};
        const u64 sum = total.fetch_add(adopted, std::memory_order_relaxed) + adopted;
        if (sum / 1000 != (sum - adopted) / 1000) {
            LOG_INFO(Render_Vulkan, "FIX-GTS-468: {} stored pipelines built ({} destroyed at once, "
                     "kept ones go to the retention trim), {} pending builds, {} cached", sum,
                     prewarm_dropped, pending_builds.size(), graphics_pipelines.size());
        }
    }
}

void PipelineCache::InstallPrewarmed(bool force) {
    if (!prewarm_enabled) {
        return;
    }
    AdoptPrewarmed(); // FIX-GTS-468
    using namespace std::chrono_literals;
    const auto start = std::chrono::steady_clock::now();
    ReportPrewarm(start);
    // Not while new pipelines are being needed: the draws come first (PERF-098: unless forced,
    // while the splash screen shows).
    if (prewarm_queued.load(std::memory_order_relaxed) == 0 ||
        (!force && start - last_pipeline_miss < 2s)) {
        return;
    }
    // The members a key is computed in are restored, so the draw sees what it would have.
    const auto saved_key = S().graphics_key;
    const auto saved_infos = S().infos;
    const auto saved_modules = S().modules;
    const auto saved_runtime_infos = S().runtime_infos;
    auto* const saved_fetch = S().fetch_shader;
    const auto budget = start + (force ? 20000us : 300us);
    do {
        std::unique_ptr<PrewarmRecord> record;
        {
            std::scoped_lock lk{prewarm_mutex};
            if (prewarm_records.empty()) {
                break;
            }
            record = std::move(prewarm_records.front());
            prewarm_records.pop_front();
        }
        --prewarm_queued;
        prewarm_cv.notify_one();
        const auto diag_install = std::chrono::steady_clock::now();
        SCOPE_EXIT {
            if (DiagPrecompile()) {
                ++g_diag_installed;
                g_diag_install_us += u64(std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - diag_install).count());
            }
        };
        if (InstallPrewarmRecord(*record)) {
#ifndef NDEBUG
            ++prewarm_stats.installed;
#endif
        } else {
#ifndef NDEBUG
            ++prewarm_stats.skipped;
#endif
            ++g_precompile_done; // PERF-098
        }
    } while (std::chrono::steady_clock::now() < budget);
    S().graphics_key = saved_key;
    S().infos = saved_infos;
    S().modules = saved_modules;
    S().runtime_infos = saved_runtime_infos;
    S().fetch_shader = saved_fetch;
#ifndef NDEBUG
    prewarm_stats.ms +=
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
#endif
}

bool PipelineCache::InstallPrewarmRecord(PrewarmRecord& record) {
    for (auto& listing : record.listings) {
        auto [it, is_new] = program_cache.try_emplace(listing->pgm_hash);
        if (is_new) {
            it.value() = std::make_unique<Program>();
            (record.race ? race_preload.programs : prewarm_programs).push_back(listing->pgm_hash); // FIX-GTS-468
            // Installation consumes metadata; make one private copy per program,
            // rather than mutating bytes still shared with reader threads.
            ApplyStoredListing(StoredListing{*listing}, *it.value());
        }
    }
    if (graphics_pipelines.contains(record.key) || pending_builds.contains(record.key)) {
        return false;
    }
    const bool tess_emulated = record.key.prim_type == AmdGpu::PrimitiveType::RectList ||
                               record.key.prim_type == AmdGpu::PrimitiveType::QuadList;
    S().infos.fill(nullptr);
    S().modules.fill(nullptr);
    S().fetch_shader = nullptr;
    if (record.pgm[u32(SwStage::Fragment)] == 0) {
        // FIX-SGT-116: a draw's build of it may have had the clip distance emulation's discard
        // shader, which isn't stored. It only discards anything when the vertex stage outputs clip
        // distances: told from the vertex permutation's stored runtime info, before any stage's
        // module is made below (a refused record made none).
        const u32 vs = u32(SwStage::Vertex);
        const auto vertex = program_cache.find(record.pgm[vs]);
        if (vertex == program_cache.end() || record.perm[vs] >= vertex->second->modules.size() ||
            VertexStageMayClip(vertex->second->modules[record.perm[vs]].spec.runtime_info,
                               profile.needs_clip_distance_emulation)) {
            return false;
        }
        // Not what the last draw left. The reader took this record because its build can't depend
        // on it (StoredBuildIgnoresPixelInfo, and VertexStageMayClip above); the caller restores
        // the draws' own.
        S().runtime_infos[u32(SwStage::Fragment)].Initialize(HwStage::Fragment, SwStage::Fragment);
    }
    for (u32 stage = 0; stage < MaxShaderStages; ++stage) {
        if (record.pgm[stage] == 0) {
            continue;
        }
        const auto it = program_cache.find(record.pgm[stage]);
        if (it == program_cache.end() || record.perm[stage] >= it->second->modules.size()) {
            return false;
        }
        auto& permutation = it->second->modules[record.perm[stage]];
        if (!permutation.info) {
            return false;
        }
        if (permutation.stored) {
            // The same SPIR-V a draw's first use would load (PERF-032), read on the reader thread.
            if (!record.spv[stage] || !IsCompleteSpirv(*record.spv[stage])) {
                return false;
            }
            // PERF-GT7-902: a race's are made by its readers already.
            permutation.module = record.race ? TakePrefetchedModule(record.pgm[stage], record.perm[stage]) : vk::ShaderModule{};
            if (!permutation.module) {
                permutation.module = CompileSPV(*record.spv[stage], instance.GetDevice(), instance.IsShaderObjectEnabled());
                race_preload.modules_late += record.race;
            }
            permutation.stored = false;
            (record.race ? race_preload.modules : prewarm_loaded).emplace_back(record.pgm[stage], record.perm[stage]); // FIX-GTS-468
        }
        if (!permutation.module) {
            return false;
        }
        // Tessellation helpers are made from the vertex outputs, which old metadata lacks; a draw
        // recovers them from the guest code, a background build cannot.
        if (tess_emulated && stage == u32(SwStage::Vertex) &&
            !permutation.info->attribute_flags_known) {
            return false;
        }
        // A mip fallback indexed at runtime takes its descriptor count from the draw's T#.
        if (std::ranges::any_of(permutation.info->images, [](const auto& image) {
                return image.mip_fallback_mode == Shader::MipStorageFallbackMode::DynamicIndex;
            })) {
            return false;
        }
        S().infos[stage] = permutation.info.get();
        S().modules[stage] = permutation.module;
        // The runtime info a draw passes is the one the permutation was specialized with.
        S().runtime_infos[stage] = permutation.spec.runtime_info;
        if (auto& fetch = permutation.spec.fetch_shader_data; !fetch.Empty()) {
            S().fetch_shader = &fetch;
        }
    }
    S().graphics_key = record.key;
    auto build = MakePipelineBuild();
    build->preloading = true;
    build->race = record.race;
    if (record.race) { // PERF-GT7-810: its own workers; not in the splash's counts or record
        build->sdata = record.sdata;
        pending_builds.emplace(record.key, build);
        QueueRacePreload(build);
        return true;
    }
    // FEAT-GTS-470: past the pipelines the precompile keeps, only the stage libraries (AMD).
    build->libraries_only = PrecompileLibrariesOnly() && ++prewarm_installed > PrecompileKeep();
    build->sdata = record.sdata;
    if (precompiled_on && PrecompiledProgressOn(instance)) {
        build->stored_name = std::move(record.name); // FIX-SGT-440
    }
    pending_builds.emplace(record.key, build);
    QueueBackgroundBuild(build);
    return true;
}

bool PipelineCache::PreservesDepthOutput() const {
#ifdef RYTY_GPU
    // FIX-GTS-484: keep going (compile mode 2) in a race skips depth-only draws like any other
    // draw while their pipeline builds. A race redraws its shadow maps every frame, so a skipped
    // draw only leaves a shadow out for a moment; waiting for it stopped the race for seconds.
    // The loading-time bakes this wait is for happen outside races. SHADGT_RACE_DEPTH_WAIT=1
    // waits in races too.
    static const bool race_depth_wait = [] {
        const char* env = std::getenv("SHADGT_RACE_DEPTH_WAIT");
        return env && env[0] == '1';
    }();
    // FIX-SGT-331: out of races too, a depth-only draw does not wait here for its new pipeline,
    // as on shadgt7 (which never had this rule). FIX-GTS-514 made that a test switch: at a car
    // selection or GT7's dealership every new car's shadow and depth passes waited, the menu
    // crawled and D-pad presses were lost while the guest clocks were held; buying a tuning part
    // in GT7 froze the picture for 100 to 226 ms. The native renderer's one-off rule (FIX-198,
    // DrawMustNotSkip) still makes a draw into a depth picture not drawn lately wait, within its
    // frame's budget. SHADGT_MENU_DEPTH_WAIT=1 waits out of races as before.
    static const bool menu_depth_wait = [] {
        const char* env = std::getenv("SHADGT_MENU_DEPTH_WAIT");
        return env && env[0] == '1';
    }();
    if (const unsigned mode = CompileMode();
        mode == 2 && !Native::DepthOnlyDrawWaits(mode, RytyGtsInRace(), race_depth_wait, menu_depth_wait)) {
        return false;
    }
#endif
    const auto& regs = Regs();
    if (!regs.depth_control.depth_enable || !regs.depth_control.depth_write_enable ||
        !regs.depth_buffer.DepthValid()) {
        return false;
    }
    // Match RefreshGraphicsKey: disabled color writes ignore stale bound color
    // attachments. Such a draw is still a depth-only bake and cannot be skipped.
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable) {
        return true;
    }
    // Shadow bakes need all depth-only draws, including on their first encounter.
    // Ordinary color rendering also writes depth but must keep its asynchronous policy.
    for (u32 cb = 0; cb < std::size(regs.color_buffers); ++cb) {
        if (regs.color_buffers[cb] && regs.color_target_mask.GetMask(cb) != 0) return false;
    }
    return true;
}

// FIX-GTS-498: FIX-GTS-468 releases the precompile's pipelines past SHADGT_PRECOMPILE_KEEP and,
// under memory pressure, the retention trim releases others. A draw that needed one again found
// no pipeline and, in keep-going mode, was skipped while it was rebuilt: GT Sport's transmission
// screen popped on every visit (bisected to the ryty-gpu merge that brought FIX-GTS-468 in;
// SHADGT_PRECOMPILE_KEEP=-1 removed it). Its rebuild is a driver-cache hit of a few ms, so such a
// draw waits for it. SHADGT_REBUILD_WAIT=0: skipped as before. Lookup mutex held.
static bool RebuildWaitOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_REBUILD_WAIT");
        return !(env && env[0] == '0');
    }();
    return on;
}

void PipelineCache::NoteReleased(const GraphicsPipelineKey& key) {
    if (RebuildWaitOn()) {
        released_graphics.try_emplace(key, u8{1});
    }
}

bool PipelineCache::CacheHas(const GraphicsPipelineKey& key) const {
    return released_graphics.contains(key) ||
           (stored_known_ready.load(std::memory_order_acquire) &&
            stored_known.contains(std::hash<GraphicsPipelineKey>{}(key)));
}

bool PipelineCache::NeverSkipped(const std::array<const Shader::Info*, MaxShaderStages>& infos) {
    return NeverSkippedReason(infos) != 0;
}

bool PipelineCache::OneOffBounded() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_ONE_OFF_BOUNDED");
        return !(env && env[0] == '0');
    }();
    // Out of a race session only: a race's loading and pre-race screen keep the waits they had
    // (GT Sport's 16384x16384 circuit shadow map is drawn once there, see RaceNeverWaits).
#ifdef RYTY_GPU
    return on && !RytyGtsInRace();
#else
    return on;
#endif
}

u32 PipelineCache::NeverSkippedReason(
    const std::array<const Shader::Info*, MaxShaderStages>& infos) {
    // FIX-GTS-498: a pipeline this session built and released is rebuilt from the driver cache.
    // FIX-SGT-001: before PERF-GTS-493's race rule, which is for new pipelines (cold compiles of
    // hundreds of ms). After it, a pipeline the trim had retired was skipped in a race while it
    // was rebuilt, and that scenery popped back in: GT7 on an 8 GB GPU went over the trim's
    // reserve in races (6437 of 7180 MiB), and 1945 pipelines were retired in one session. A
    // rebuild here is a driver-cache hit of a few ms. (FIX-GTS-504 before the merge of 11-17.)
    // FIX-SGT-036 (SHADGT_RACE_REBUILD_WAIT=1: waits in races too, as before): not while a race
    // runs. GT Sport's precompile keeps 1024 of its ~8000 stored pipelines and releases the rest
    // at once (FIX-GTS-468), so a race asked for released ones all the time: 1582 waits at
    // Alsace, the command thread (and the recorder behind it) held 1.35 s, up to 305 ms a draw.
    // In a race such a rebuild goes on in the background like a new build, with a wait of its
    // own (ReleasedRebuildWait): the ones that come from the driver cache in a millisecond or two
    // land at once (1565 of those 1582), and a slow one is skipped until it is built.
    static const bool race_rebuild_wait = [] {
        const char* env = std::getenv("SHADGT_RACE_REBUILD_WAIT");
        return env && env[0] == '1';
    }();
    if (!released_graphics.empty() && released_graphics.contains(S().graphics_key) &&
        (race_rebuild_wait || !RaceNeverWaits())) {
        return 2;
    }
    if (RaceNeverWaits()) return 0; // PERF-GTS-493
    // shadgt7 FIX-198: a one-off target's draw past its bounded wait (SetForceWait) waits for its
    // pipeline. FIX-GTS-517: not one in its bounded wait (SetWaitForShaders, PERF-GT7-020): its
    // build is handed back (skipped_build) and waited for out of the lookup lock until the frame's
    // deadline (Rasterizer::AcquireGraphicsPipelineWaiting, FIX-GT7-109), as on shadgt7. The
    // 11-09 merge made it wait here, under the lock and without a deadline: with shaders not
    // compiled GT7's dealership stopped up to 1.9 s a draw (DIAG-GTS-515).
    // SHADGT_ONE_OFF_BOUNDED=0: as the merge did.
    if (force_wait || (wait_for_shaders && !OneOffBounded())) return 1;
    if (const auto* fragment = infos[u32(Shader::SwStage::Fragment)];
        fragment && IsGt7OneShotShader(fragment->pgm_hash)) return 3;
    // A loading-time shadow bake may run only once. Preserve depth-only output
    // without forcing ordinary menu color draws to wait for compilation.
    if (PreservesDepthOutput()) {
        return 4;
    }
    if (LearnedOneOffWait(Regs())) return 5;
    // Keep going: rendering must not wait for a cosmetic pipeline.
    if (CompileMode() == 2) return 0;
    // FIX-064: tessellated draws wait for their pipeline. On GT Sport's race summary they are
    // the driver figure; skipped while each of its pipelines built, parts of it blinked out
    // frame after frame. -DisablePerf 88 skips them like other draws.
    // FIX-115: not during a race, though: there a tessellated car or road part that builds for
    // 0.3-2 s stopped the race that long. It shows a moment later instead (the quick wait still
    // draws the ones that build fast). -DisablePerf 138 waits in races too.
    static const bool wait_for_tessellation = Common::PerfFeatureEnabled(88);
    static const bool skip_in_races = Common::PerfFeatureEnabled(138);
#ifdef RYTY_GPU
    if (AsyncMenuPipelines() || (skip_in_races && RytyGtsInRace())) {
        return 0;
    }
#endif
    return wait_for_tessellation && infos[u32(Shader::SwStage::TessellationControl)] != nullptr
               ? 6
               : 0;
}

u32 PipelineCache::WaitReason() {
    // DIAG-GTS-515: in the order of the skip condition (GetGraphicsPipeline).
    if (LegacyWaits()) return 0;
    if (WritesMemory(S().infos)) return 1;
    if (const u32 rule = NeverSkippedReason(S().infos); rule != 0) return 2 + rule;
    if (MenusWait()) return 2;
    return 9;
}

bool PipelineCache::WritesMemory(const std::array<const Shader::Info*, MaxShaderStages>& infos) {
    // PERF-076: a draw that writes buffers or images is never skipped. GT Sport's results screen
    // writes data later draws read as vertex descriptors; skipping those draws left garbage
    // there and the renderer ran out of memory on it.
    for (const auto* info : infos) {
        if (!info) {
            continue;
        }
        if (info->has_storage_images) {
            return true;
        }
        for (const auto& buffer : info->buffers) {
            if (buffer.is_written) {
                return true;
            }
        }
        for (const auto& image : info->images) {
            if (image.is_written) {
                return true;
            }
        }
    }
    return false;
}

bool PipelineCache::AsyncPipelines() {
    static const bool enabled = [] {
        const char* env = std::getenv("SHADGT_ASYNC_PIPELINES");
#ifdef RYTY_GPU
        // PERF-100: GPU.compile_freeze (on by default) pauses the game while a new pipeline
        // compiles instead of skipping its draws.
        // PERF-103: GPU.compile_mode 0 (pause) waits; slow motion and keep going build in
        // the background.
        const bool by_default = CompileMode() != 0;
#else
        const bool by_default = false;
#endif
        const bool on = env ? env[0] != '0' : by_default;
        return on && Common::PerfFeatureEnabled(76);
    }();
    return enabled;
}

void PipelineCache::ReportSkippedBuilds(std::chrono::steady_clock::time_point now) {
#ifndef NDEBUG
    // DIAG-GT7-012 (port): the builds draws are skipped for, every 2 s while there are any. In a
    // GT7 race on a new track ~4,000 draws a second were skipped for three minutes (the catch-up
    // never ended) while a few builds finished in 2 s, often none. Here, not in ReportPrewarm,
    // which runs only with the background prewarm (GPU.precompile_shaders).
    if (now - skipped_builds_reported < std::chrono::seconds{2}) {
        return;
    }
    skipped_builds_reported = now;
    u32 count = 0;
    u32 started = 0;
    const PipelineBuild* oldest = nullptr;
    const PipelineBuild* most = nullptr;
    for (const auto& [key, build] : pending_builds) {
        if (!build->async || build->skips.load(std::memory_order_relaxed) == 0 ||
            build->done.wait_for(std::chrono::microseconds{0}) == std::future_status::ready) {
            continue;
        }
        ++count;
        started += build->started.load(std::memory_order_relaxed) ? 1 : 0;
        if (!oldest || build->queued < oldest->queued) {
            oldest = build.get();
        }
        if (!most || build->skips.load(std::memory_order_relaxed) >
                         most->skips.load(std::memory_order_relaxed)) {
            most = build.get();
        }
    }
    if (count == 0) {
        return;
    }
    const auto describe = [&](const PipelineBuild& build) {
        return fmt::format("{:#x}, queued {:.1f} s ago, {}, {} draws skipped",
                           std::hash<GraphicsPipelineKey>{}(build.key),
                           std::chrono::duration<double>(now - build.queued).count(),
                           build.started.load(std::memory_order_relaxed) ? "building"
                                                                         : "not started",
                           build.skips.load(std::memory_order_relaxed));
    };
    size_t screen = 0;
    {
        std::scoped_lock lk{on_screen_mutex};
        screen = on_screen.size();
    }
    LOG_WARNING(Render_Vulkan,
                "DIAG-GT7-012: {} pipelines still building for skipped draws ({} started, {} "
                "jobs queued, {} on screen waiting); the oldest {}; the most skipped {}",
                count, started, build_workers ? build_workers->Pending() : 0, screen,
                describe(*oldest), describe(*most));
#endif
}

void PipelineCache::ReportPrewarm(std::chrono::steady_clock::time_point now) {
#ifndef NDEBUG
    auto& stats = prewarm_stats;
    if (now - stats.since < std::chrono::seconds{2}) {
        return;
    }
    if (async_stats.deferred + async_stats.installed + async_stats.skipped_draws +
            async_stats.skipped_translating !=
        0) {
        LOG_WARNING(Render_Vulkan,
                    "PERF-076 background pipelines in {:.1f} s: {} new ones built without a wait, "
                    "{} ready and installed, {} draws skipped meanwhile; SHD-005: {} draws "
                    "skipped while their shaders translated",
                    std::chrono::duration<double>(now - stats.since).count(),
                    async_stats.deferred, async_stats.installed, async_stats.skipped_draws,
                    async_stats.skipped_translating);
        async_stats = {};
    }
    const u64 built = prewarm_built.load();
    if (stats.installed + stats.hits + stats.cancelled + stats.promoted != 0 ||
        built != stats.built_before) {
        LOG_WARNING(Render_Vulkan,
                    "PERF-038 background builds in {:.1f} s: {} queued ({} skipped, {:.1f} ms on "
                    "this thread), {} built ({} in all), {} used by draws without waiting, {} "
                    "built for a draw instead, {} moved ahead by the read-ahead; {} waiting; "
                    "reader {}/{}{}",
                    std::chrono::duration<double>(now - stats.since).count(), stats.installed,
                    stats.skipped, stats.ms, built - stats.built_before, built, stats.hits,
                    stats.cancelled, stats.promoted,
                    build_workers ? build_workers->BackgroundQueued() : 0, prewarm_read.load(),
                    prewarm_total.load(), prewarm_reader_done.load() ? " (done)" : "");
    }
    const u64 built_now = built;
    stats = {};
    stats.built_before = built_now;
    stats.since = now;
#else
    (void)now;
#endif
}

} // namespace Vulkan
