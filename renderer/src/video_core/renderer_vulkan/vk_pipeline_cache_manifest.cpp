// REFACTOR-SGT-308: PipelineCache's warm compute, the shader manifest, pretranslation and compile packs, moved from vk_pipeline_cache.cpp.
#include "video_core/renderer_vulkan/vk_pipeline_cache_internal.h"
#include "common/bindless_switch.h"

namespace Vulkan {


static std::vector<u32> ReadWords(const std::filesystem::path& file) {
    std::vector<u32> words;
    if (std::FILE* f = std::fopen(file.string().c_str(), "rb")) {
        std::fseek(f, 0, SEEK_END);
        const long size = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        if (size > 0 && size % 4 == 0) {
            words.resize(size_t(size) / 4);
            if (std::fread(words.data(), 4, words.size(), f) != words.size()) words.clear();
        }
        std::fclose(f);
    }
    return words;
}
static std::vector<u32> ReadRecordCode(u64 hash, u64 code_xxh, u32 code_words) {
    auto code = ReadWords(g_capture_dir / fmt::format("{:016x}-{:016x}.code", hash, code_xxh));
    if (code.size() == code_words) return code;
    if (g_programs_dir.empty()) return {};
    auto program = ReadWords(g_programs_dir / fmt::format("{:016x}.bin", hash));
    if (program.size() < code_words) return {};
    program.resize(code_words);
    if (XXH3_64bits(program.data(), program.size() * sizeof(u32)) != code_xxh) return {};
    return program;
}

// FIX-SGT-099: the hold can end before the pre-translation does (15 minutes at most), and its
// workers kept every logical CPU at normal priority while the game played. They follow the hold
// now. SHADGT_PRETRANSLATE_FOLLOW_HOLD=0: as they started, as before.
static bool PretranslateFollowsHold() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_PRETRANSLATE_FOLLOW_HOLD");
        return !(env && env[0] == '0');
    }();
    return on;
}

std::filesystem::path PipelineCache::WarmComputeDir() {
    const auto& serial = Common::Singleton<Common::ElfInfo>::Instance()->GameSerial();
    return Common::FS::GetUserPath(Common::FS::PathType::CacheDir) /
           fmt::format("{}.warm_compute", serial);
}

void PipelineCache::WarmComputePipelines(std::stop_token stop) {
    Common::SetCurrentThreadName("shadGT:WarmCompute");
    Common::PreferCompileCores();
    SCOPE_EXIT { Common::ReleaseCompileCores(); };
    Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
    const auto policy_suffix = fmt::format("-{:#018x}", ComputePipeline::RecipePolicy(instance, profile));
    const auto files = ListComputeWarmRecipes(WarmComputeDir(), policy_suffix);
    u32 warmed = 0;
    for (const auto& file : files) {
        if (stop.stop_requested()) return;
        if (ComputePipeline::WarmFromRecipe(instance, profile, *pipeline_cache, file, stop)) ++warmed;
    }
    LOG_INFO(Render_Vulkan, "PERF-GT7-037: warmed {} of {} compute recipes", warmed, files.size());
}

// FIX-GT7-897: see vk_driver_base_guard.h. The recipes say how to make the pipelines before the game
// asks for any; with bindless on (GT7 on a monitor) they are not asked here (FIX-SGT-506 builds them
// ahead, no more), and the generation base.txt names is used.
void PipelineCache::CheckDriverBase() {
    if (!Common::IsGt7() || instance.GetVendorID() != 0x10de || instance.IsPipelineBinarySupported() ||
        !PipelineCacheFiles::On(instance)) {
        return;
    }
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_CACHE_BASE_GUARD");
        return !(env && env[0] == '0');
    }();
    const auto& folder = PipelineCacheFiles::detail::Folder(instance);
    if (folder.empty()) return;
    const auto start = std::chrono::steady_clock::now();
    auto* const pack = PipelineCacheFiles::detail::Pack(instance);
    const auto path = folder / "base.txt";
    DriverBase::Contents contents;
    {
        std::ifstream in{path, std::ios::binary};
        const std::string text{std::istreambuf_iterator<char>{in}, {}};
        if (auto read = DriverBase::Decode(text)) {
            contents = std::move(*read);
        } else {
            // None yet, or damaged: the files' names still tell.
            contents.current = contents.newest = PipelineCacheFiles::detail::NewestGeneration(pack);
        }
    }
    auto& generation = PipelineCacheFiles::detail::Generation();
    generation = contents.current;
    if (!on) {
        LOG_WARNING(Render_Vulkan, "[cache] FIX-GT7-897: not checked (SHADGT_CACHE_BASE_GUARD=0), generation {}",
                    contents.current);
        return;
    }

    const auto dir = WarmComputeDir();
    std::vector<std::string> recipes;
    for (const auto& file : ListComputeWarmRecipes(
             dir, fmt::format("-{:#018x}", ComputePipeline::RecipePolicy(instance, profile)))) {
        recipes.push_back(file.filename().string());
    }
    std::ranges::reverse(recipes); // the smallest first: a refused one is compiled
    const u32 was = contents.current;
    const std::string before = DriverBase::Encode(contents);
    std::unordered_set<u64> made;
    u32 taken = 0, refused = 0;
    const auto ask = [&](u32 of_generation, const std::string& recipe, u64& holds) {
        auto answer = DriverBase::Answer::None;
        ComputePipeline::WarmFromRecipe(
            instance, profile, *pipeline_cache, dir / recipe, {},
            [&](const vk::ComputePipelineCreateInfo& info) {
                answer = PipelineCacheFiles::Ask(instance, instance.GetDevice(), info, of_generation, holds, made);
            });
        taken += answer == DriverBase::Answer::Taken;
        refused += answer == DriverBase::Answer::Refused;
        return answer;
    };
    const auto verdict = DriverBase::Judge(contents, recipes, ask);

    const char* said = "too little to go by, as before";
    const char* kept = nullptr; // why a loss is left as it is
    const bool writable = pack && pack->Writable();
    if (verdict == DriverBase::Verdict::Good) {
        said = "the driver takes the stored pipelines";
    } else if (verdict == DriverBase::Verdict::Back) {
        said = "the driver takes an earlier generation's pipelines again";
    } else if (verdict == DriverBase::Verdict::Gone) {
        said = "the driver takes none of the stored pipelines any more (NVIDIA's own cache was emptied): "
               "all are built once more, the older files stay";
        // The files of GT7's 216,787 pipelines take about 11 GB.
        std::error_code error;
        const auto space = std::filesystem::space(folder, error);
        if (!writable) {
            kept = "another copy of the game writes the store";
        } else if (error || space.available < (u64{20} << 30)) {
            kept = "the new files need 20 GB free on the store's disk";
        } else {
            DriverBase::BeginGeneration(contents);
        }
    }
    // A new generation only with its number on the disk: it would be begun again at every start.
    if (const std::string after = DriverBase::Encode(contents); after != before && writable &&
        !PipelineCacheFiles::detail::WriteWhole(path, reinterpret_cast<const u8*>(after.data()), after.size())) {
        LOG_WARNING(Render_Vulkan, "[cache] FIX-GT7-897: {} not written", path.string());
        if (verdict == DriverBase::Verdict::Gone && !kept) {
            contents.current = was;
            kept = "base.txt can't be written";
        }
    }
    if (kept) {
        said = "the driver takes none of the stored pipelines any more, but nothing is built anew; the files stay "
               "as they are and the next start checks again";
        PipelineCacheFiles::detail::KeepRefused() = true;
    }
    generation = contents.current;
    if (contents.current != was && verdict == DriverBase::Verdict::Gone) {
        SetPrecompileReason("NVIDIA's shader cache was emptied: all shaders are built once more");
    }
    LOG_WARNING(Render_Vulkan, "[cache] FIX-GT7-897: {}{}{}{}; {} taken, {} refused, generation {} (was {}), {:.0f} ms",
                said, kept ? " (" : "", kept ? kept : "", kept ? ")" : "", taken, refused, contents.current, was,
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
}

// A pause the destructor can cut short (the thread is joined with the cache).
static void SleepUnlessStopped(std::stop_token stop, std::chrono::milliseconds total) {
    using namespace std::chrono_literals;
    for (auto left = total; left > 0ms && !stop.stop_requested(); left -= 100ms) {
        std::this_thread::sleep_for(std::min(left, 100ms));
    }
}

// PERF-GT7-111/117: one record translated again from its code, its reads replayed (a read not
// replayed as recorded gives zeros and is counted in `log`), as QueueTranslation and the worker
// make it: the frontend, the SPIR-V and the key. `code` and `user_data` outlive `info`.
static bool ReplayManifestRecord(const Shader::Profile& profile, Shader::Pools& pools,
                                 ManifestRecord& r, std::span<const u32> code,
                                 const std::array<u32, Shader::ShaderParams::NumShaderUserData>& user_data,
                                 std::unique_ptr<Shader::Info>& info, std::vector<u32>& spv,
                                 std::optional<Shader::StageSpecialization>& spec,
                                 Common::GuestReadLog& log) {
    Shader::Gcn::FetchOverride fetch_override;
    if (r.has_fetch_data) {
        fetch_override.ok = r.fetch_ok;
        fetch_override.data.size = r.fetch_size;
        fetch_override.data.vertex_offset_sgpr = r.vertex_offset_sgpr;
        fetch_override.data.instance_offset_sgpr = r.instance_offset_sgpr;
        for (const auto& attribute : r.attributes) {
            fetch_override.data.attributes.push_back(attribute);
        }
    }
    const Shader::ShaderParams params{
        .user_data = std::span<const u32, Shader::ShaderParams::NumShaderUserData>{user_data},
        .code = code,
        .hash = r.hash,
    };
    info = std::make_unique<Shader::Info>(Shader::HwStage(r.hw_stage), Shader::SwStage(r.sw_stage),
                                          params);
    // As QueueTranslation: the vertex attributes' V#s are pinned while translating (their reads
    // are in the record).
    const char* pin_fetch = std::getenv("SHADGT_PIN_FETCH_SHARPS");
    info->pin_fetch_sharps = !pin_fetch || pin_fetch[0] != '0';
    info->pgm_base = r.code_base;
    Shader::RuntimeInfo compiled = r.runtime_info;
    auto binding = r.start;
    log.spans = std::move(r.spans);
    log.bytes = std::move(r.bytes);
    log.replay = true;
    log.next = 0;
    log.misses = 0;
    auto* const previous_log = Common::t_guest_read_log;
    const auto* const previous_fetch = Shader::Gcn::t_fetch_override;
    const auto* const previous_snapshots = Shader::t_fetch_code_snapshots;
    Common::t_guest_read_log = &log;
    Shader::Gcn::t_fetch_override = r.has_fetch_data ? &fetch_override : nullptr;
    Shader::t_fetch_code_snapshots = nullptr;
    SCOPE_EXIT {
        Common::t_guest_read_log = previous_log;
        Shader::Gcn::t_fetch_override = previous_fetch;
        Shader::t_fetch_code_snapshots = previous_snapshots;
    };
    try {
        Common::RecoverableScope recoverable;
        const auto program = Shader::TranslateProgram(code, pools, *info, compiled, profile);
        spv = Shader::Backend::SPIRV::EmitSPIRV(profile, compiled, program, binding);
        // As the worker makes a translation's key: from the translated info and its layout.
        spec.emplace(*info, r.runtime_info, profile, r.start, info->translated_fetch_shader.get(),
                     &compiled);
        KeepCompiledTessellationLayout(*spec, compiled);
    } catch (...) {
        spec.reset();
        return false;
    }
    return true;
}

static bool ManifestRecordUsable(const ManifestRecord& r) {
    // Geometry shaders are not recorded (see the recording). shadGT's records carry their fetch
    // shader as a description; a record that needs fetch code (shadgt7's v1) is not replayed.
    return Shader::SwStage(r.sw_stage) != Shader::SwStage::Geometry &&
           (r.fetch_words == 0 || r.has_fetch_data);
}

void PipelineCache::VerifyManifest(std::stop_token stop) {
    Common::SetCurrentThreadName("shadGT:ManifestVerify");
    Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
    SleepUnlessStopped(stop, std::chrono::seconds{5});
    Shader::Pools pools;
    u32 records = 0, same = 0, differ = 0, failed = 0, no_code = 0, with_misses = 0;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(g_manifest_dir, ec)) {
        if (stop.stop_requested()) break;
        if (entry.path().extension() != ".rec") continue;
        ManifestRecord r;
        if (!ReadManifestRecord(entry.path(), r) || !ManifestRecordUsable(r)) {
            ++failed;
            continue;
        }
        // FEAT-GTS-470: another GPU's SPIR-V hash can't match one made here.
        if (r.origin_vendor != g_manifest_vendor || r.origin_device != g_manifest_device) continue;
        ++records;
        const auto code =
            ReadRecordCode(r.hash, r.code_xxh, r.code_words); // FEAT-GTS-470
        if (code.size() != r.code_words) {
            ++no_code;
            continue;
        }
        const auto user_data = r.user_data;
        const u64 expected = r.spv_xxh;
        std::unique_ptr<Shader::Info> info;
        std::vector<u32> spv;
        std::optional<Shader::StageSpecialization> spec;
        Common::GuestReadLog log;
        if (!ReplayManifestRecord(profile, pools, r, code, user_data, info, spv, spec, log)) {
            ++failed;
            continue;
        }
        with_misses += log.misses != 0 || log.next != log.spans.size() ? 1 : 0;
        if (XXH3_64bits(spv.data(), spv.size() * sizeof(u32)) == expected) {
            ++same;
        } else {
            ++differ;
            if (differ <= 5) {
                LOG_WARNING(Render_Vulkan,
                            "PERF-GT7-111: {:#x} translated again differs ({} reads replayed of "
                            "{}, {} missed)",
                            r.hash, log.next, log.spans.size(), log.misses);
            }
        }
    }
    LOG_WARNING(Render_Vulkan,
                "PERF-GT7-111: manifest verification: {} records, {} same SPIR-V, {} different, "
                "{} failed or unusable, {} without local code, {} with reads not replayed as "
                "recorded",
                records, same, differ, failed, no_code, with_misses);
}

// FEAT-GTS-470: a record another GPU made carries that GPU's device-dependent runtime fields; a
// draw here builds them from this GPU's profile, so as made they never match (Radeon 610M with an
// RTX 4070's records: 372 of 800 translations in game differed only in vertex_order_check). Made
// this GPU's for the common case; draws outside it translate as before (a miss, never wrong: the
// translation itself is always made here, with this profile).
static void NormalizeForeignRecord(ManifestRecord& r, const Shader::Profile& profile) {
    if (Shader::HwStage(r.hw_stage) != Shader::HwStage::Fragment) return;
    auto& fs = r.runtime_info.hw.fs;
    // AMD-307: on wherever the profile checks the vertex order, unless the draw is tessellation
    // emulated or its exports reach location 30 (neither recorded; both rare).
    fs.vertex_order_check = profile.vertex_order_check;
    // Clip distances are emulated only where the profile needs it (NVIDIA). Where it does, a
    // record without them stays as it is: whether the draw had clip distances isn't recorded.
    if (!profile.needs_clip_distance_emulation) fs.clip_distance_emulation = false;
}

// FEAT-SGT-118 (SHADGT_PRECOMPILE_COMPUTE=1; off by default): while the splash holds the game for
// the start-up pre-translation, its compute translations are built once each and dropped, so the
// driver's cache has them when the game first dispatches them. Compute pipelines have no recipe a
// list could ship (warm recipes hold SPIR-V): this is how a first launch gets them ahead. Built by
// code and layout, not by key: the game often asks for the same code under another permutation.
static bool PrecompileComputeOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_PRECOMPILE_COMPUTE");
        return env && env[0] == '1';
    }();
    return on;
}

// Only while the game is held: a compile in play would cost frames. The hold usually outlasts the
// pre-translation (the precompile waits for it); only its time limit ends it during these builds.
static bool ComputeAheadWanted() {
    return PrecompileHoldsGame();
}

// The splash's step of its own (GetComputeAheadProgress), built once the translations are made.
// Returns the recipes built or refused by the driver (ComputeAheadRecords maps their records).
static std::unordered_set<u64> PrecompileCompute(const Instance& instance,
                                                 const Shader::Profile& profile,
                                                 vk::PipelineCache cache, ComputeAheadQueue& queue,
                                                 u32 offered, std::stop_token stop) {
    const auto started = std::chrono::steady_clock::now();
    const size_t distinct = queue.Size();
    g_compute_ahead_done = 0;
    g_compute_ahead_total = distinct;
    g_compute_ahead_active = true;
    SCOPE_EXIT { g_compute_ahead_active = false; };
    auto counts = queue.Run(
        [&] { return !stop.stop_requested() && ComputeAheadWanted(); },
        [&](const std::vector<u32>& words) {
            try {
                return ComputePipeline::WarmFromWords(instance, profile, cache, words, stop,
                                                      &ComputeAheadWanted);
            } catch (const std::exception& e) {
                LOG_WARNING(Render_Vulkan, "FEAT-SGT-118: compute code not built ahead: {}",
                            e.what());
                return false;
            }
        },
        g_compute_ahead_done);
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-118: compute ahead: {} translations, {} distinct, {} built, {} failed or "
                "refused, {} left once the game was released, in {:.1f} s",
                offered, distinct, counts.built, counts.failed, counts.left,
                std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
    return std::move(counts.attempted);
}

// FIX-SGT-097: whether the store has a program. An end or a failed write between a permutation's
// two writes leaves its SPIR-V alone in a slot, which is never given again: looked past, or that
// program would be translated again into one more slot at every start.
static bool StoreHasProgram(u64 pgm_hash) {
    const auto& store = Storage::DataBase::Instance();
    for (u64 idx = 0;; ++idx) {
        if (store.Exists(Storage::BlobType::ShaderMeta,
                         fmt::format("{:#018x}", HashCombine(pgm_hash, idx)))) {
            return true;
        }
        if (!store.Exists(Storage::BlobType::ShaderBinary,
                          fmt::format("{:#018x}_{}", pgm_hash, idx))) {
            return false;
        }
    }
}

// FIX-SGT-119 (on unless SHADGT_PRETRANSLATE_STORED=0): a program the store already has is not left
// alone any more. A start once skipped every record of such a program, so no recipe was mapped to
// it, and ImportForeignPipelines left those recipes unresolved: a preparation run stores its menus'
// translations, and 920 of a list's 1,661 recipes named one of those programs (GT7, 13.71). Now a
// record is skipped only when recipe-perms.txt already maps it to a permutation the store still
// has; otherwise it is replayed, and mapped to a stored permutation of the same specialization,
// or stored as a new one beside them. Off: the old rule.
static bool PretranslateStoredOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_PRETRANSLATE_STORED");
        return !(env && env[0] == '0');
    }();
    return on;
}

// FIX-SGT-119: what earlier starts mapped (recipe-perms.txt: program, record SPIR-V hash, permutation).
static std::unordered_map<u64, std::vector<std::pair<u64, size_t>>> ReadRecipePerms() {
    std::unordered_map<u64, std::vector<std::pair<u64, size_t>>> mapped;
    // PERF-SGT-443: in the store's pack (a file of earlier builds read too).
    const std::string text = Storage::DataBase::Instance().ReadStoreText("recipe-perms.txt");
    const char* at = text.c_str();
    unsigned long long pgm{}, spv{}, perm{};
    int used = 0;
    while (std::sscanf(at, "%llx %llx %llu%n", &pgm, &spv, &perm, &used) == 3) {
        mapped[u64(pgm)].emplace_back(u64(spv), size_t(perm));
        at += used;
    }
    return mapped;
}

void PipelineCache::PretranslateManifest(std::stop_token stop) {
    Common::SetCurrentThreadName("shadGT:Pretranslate");
    SCOPE_EXIT { g_pretranslate_pending = false; }; // FEAT-GTS-469
    if (stop.stop_requested() || !use_stored_shaders || !Storage::DataBase::Instance().IsOpened()) {
        LOG_WARNING(Render_Vulkan, "PERF-GT7-117: no shader store, nothing pre-translated");
        return;
    }
    std::vector<std::filesystem::path> files;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(g_manifest_dir, ec)) {
        if (entry.path().extension() == ".rec") files.push_back(entry.path());
    }
    std::sort(files.begin(), files.end());
    const bool keep_stored = PretranslateStoredOn();
    const auto mapped = keep_stored ? ReadRecipePerms()
                                    : std::unordered_map<u64, std::vector<std::pair<u64, size_t>>>{};
    // FIX-SGT-267: every start opened and read every record (51,257 in GT Sport, 43,623 in GT7)
    // to find, at the first check below, that an earlier start had translated it: 1-3 s with the
    // splash holding the game, after a fixed 2 s wait. A record is named <program>-<record SPIR-V
    // hash>.rec, the key recipe-perms.txt maps, so a record mapped to a permutation the store
    // still has (one listing of its metadata, not a check per record) is left out unread. Only
    // what is left is translated, and the wait is kept only when something is.
    // SHADGT_PRETRANSLATE_BY_NAME=0: every record is read, as before.
    u32 skipped_by_name = 0;
    if (const char* by_name = std::getenv("SHADGT_PRETRANSLATE_BY_NAME");
        keep_stored && !mapped.empty() && !(by_name && by_name[0] == '0')) {
        const auto filter_start = std::chrono::steady_clock::now();
        std::unordered_set<u64> stored_perms;
        for (const auto& [name, time] :
             Storage::DataBase::Instance().ListBlobs(Storage::BlobType::ShaderMeta)) {
            stored_perms.insert(std::strtoull(name.c_str(), nullptr, 16));
        }
        const size_t listed = files.size();
        std::erase_if(files, [&](const std::filesystem::path& file) {
            unsigned long long pgm{}, spv{};
            const auto name = file.filename().string();
            if (name.size() != 37 || std::sscanf(name.c_str(), "%16llx-%16llx.rec", &pgm, &spv) != 2) {
                return false;
            }
            const auto it = mapped.find(u64(pgm));
            return it != mapped.end() && std::ranges::any_of(it->second, [&](const auto& line) {
                       return line.first == u64(spv) &&
                              stored_perms.contains(HashCombine(u64(pgm), u64{line.second}));
                   });
        });
        skipped_by_name = u32(listed - files.size());
        LOG_WARNING(Render_Vulkan,
                    "FIX-SGT-267: {} of {} manifest records translated by an earlier start, left "
                    "unread ({} stored translations listed in {:.0f} ms); {} to look at",
                    skipped_by_name, listed, stored_perms.size(),
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                              filter_start).count(),
                    files.size());
    }
    if (files.empty()) {
        return;
    }
    SleepUnlessStopped(stop, std::chrono::seconds{2});
    if (stop.stop_requested()) return;
    // FEAT-GTS-470: the folder holds every GPU's records; another GPU's are made this GPU's
    // (NormalizeForeignRecord). SHADGT_MANIFEST_FOREIGN=0: this GPU's records only.
    const char* foreign_env = std::getenv("SHADGT_MANIFEST_FOREIGN");
    const bool use_foreign = !(foreign_env && foreign_env[0] == '0');
    g_pretranslate_total = files.size(); // FEAT-GTS-469
    g_pretranslate_done = 0;
    g_pretranslate_active = !files.empty();
    SCOPE_EXIT { g_pretranslate_active = false; };
    const auto start_time = std::chrono::steady_clock::now();
    std::atomic<u32> stored{0}, already{skipped_by_name}, unreplayed{0}, failed{0}, no_code{0}, duplicate{0};
    std::atomic<u32> in_use{0}, foreign{0}, matched{0}, matched_direct{0};
    std::mutex mutex;
    struct Stored {
        u32 next_idx = 0;
        std::vector<Shader::StageSpecialization> specs;
        std::vector<size_t> perms; // FEAT-GTS-470: the permutation each spec was stored at
        // FIX-SGT-119: a program the store had at the start, and its stored permutations' specs.
        bool in_store = false;
        std::once_flag listed;
        std::vector<std::pair<size_t, Shader::StageSpecialization>> stored;
    };
    static const Shader::Info peek_info{}; // a spec compares only with an info set (Valid)
    // FEAT-GTS-470: which local permutation each record became (program, the record's SPIR-V
    // hash, permutation), for importing other GPUs' pipelines (ImportForeignPipelines).
    std::vector<std::array<u64, 3>> recipe_perms;
    std::unordered_set<u64> unwritten; // FIX-SGT-097: permutations reserved, not (yet) on disk
    const bool write_now = PretranslateWritesNow();
    // FEAT-SGT-118: only for a start the splash holds for, and only as long as it holds.
    const bool compute_ahead = PrecompileComputeOn() && PrecompileHoldsGame();
    ComputeAheadQueue compute_queue;
    ComputeAheadRecords compute_records; // mapped once built (recipe-perms.txt, below)
    std::atomic<u32> compute_offered{0};
    std::unordered_map<u64, Stored> programs;
    // FEAT-GTS-469: while the splash precompile holds the game for it, every logical processor
    // translates at normal priority; during play a few low-priority threads, as before.
    // FIX-SGT-099: and from the hold's end as during play.
    PretranslateCrew crew{std::thread::hardware_concurrency(), PrecompileHoldsGame(),
                          PretranslateFollowsHold(), files.size()};
    const auto work = [&] {
        PretranslateCrew::Worker worker{
            crew,
            [] {
                Common::SetCurrentThreadPriority(Common::ThreadPriority::Normal);
                // FEAT-GTS-470: and on every core (without a set of its own a thread runs on the
                // process default, the game's cores only when a core owner is set, PERF-GT7-048).
                Common::AllowAllCores();
            },
            [] { Common::SetCurrentThreadPriority(Common::ThreadPriority::Low); }};
        Shader::Pools pools;
        while (!stop.stop_requested()) {
            const auto taken = worker.TakeRecord();
            if (!taken) break;
            ++g_pretranslate_done; // FEAT-GTS-469: counted as taken up
            ManifestRecord r;
            if (!ReadManifestRecord(files[*taken], r) || !ManifestRecordUsable(r)) {
                ++failed;
                continue;
            }
            if (r.origin_vendor != g_manifest_vendor || r.origin_device != g_manifest_device) {
                if (!use_foreign) continue; // FEAT-GTS-470
                NormalizeForeignRecord(r, profile);
                ++foreign;
            }
            if (keep_stored) {
                // FIX-SGT-119: mapped by an earlier start, to a permutation the store still has.
                const auto it = mapped.find(r.hash);
                if (it != mapped.end() &&
                    std::ranges::any_of(it->second, [&](const auto& line) {
                        return line.first == r.spv_xxh &&
                               Storage::DataBase::Instance().Exists(
                                   Storage::BlobType::ShaderMeta,
                                   fmt::format("{:#018x}", HashCombine(r.hash, u64{line.second})));
                    })) {
                    ++already;
                    continue;
                }
            }
            Stored* entry = nullptr;
            {
                std::scoped_lock lk{mutex};
                auto [it, added] = programs.try_emplace(r.hash);
                if (added && StoreHasProgram(r.hash)) {
                    if (keep_stored) {
                        it->second.in_store = true; // FIX-SGT-119: mapped onto what it has
                    } else {
                        it->second.next_idx = ~0u; // the store has this program: left alone
                    }
                }
                if (it->second.next_idx == ~0u) {
                    ++already;
                    continue;
                }
                entry = &it->second;
            }
            if (entry->in_store) {
                // FIX-SGT-119: its stored permutations' specs, read once, outside the lock.
                std::call_once(entry->listed, [&] {
                    auto& store = Storage::DataBase::Instance();
                    u32 missing = 0;
                    for (size_t idx = 0; idx < 512 && missing < 8; ++idx) {
                        const auto name = fmt::format("{:#018x}", HashCombine(r.hash, u64{idx}));
                        if (!store.Exists(Storage::BlobType::ShaderMeta, name)) {
                            ++missing;
                            continue;
                        }
                        missing = 0;
                        if (!store.Exists(Storage::BlobType::ShaderBinary,
                                          fmt::format("{:#018x}_{}", r.hash, idx))) {
                            continue;
                        }
                        std::vector<u8> blob;
                        store.Load(Storage::BlobType::ShaderMeta, name, blob);
                        Shader::StageSpecialization spec{};
                        spec.info = &peek_info;
                        size_t stored_idx{};
                        if (PeekShaderSpec(std::move(blob), spec, stored_idx) && stored_idx == idx) {
                            entry->stored.emplace_back(idx, std::move(spec));
                        }
                    }
                });
            }
            const auto code =
                ReadRecordCode(r.hash, r.code_xxh, r.code_words); // FEAT-GTS-470
            if (code.size() != r.code_words) {
                ++no_code;
                continue;
            }
            const auto user_data = r.user_data;
            std::unique_ptr<Shader::Info> info;
            std::vector<u32> spv;
            std::optional<Shader::StageSpecialization> spec;
            Common::GuestReadLog log;
            if (!ReplayManifestRecord(profile, pools, r, code, user_data, info, spv, spec, log)) {
                ++failed;
                continue;
            }
            if (log.misses != 0 || log.next != log.spans.size()) {
                ++unreplayed;
                continue;
            }
            // As the harvest stores a worker's translation.
            info->pinned_fetch_sharps.clear();
            info->pin_fetch_sharps = false;
            if (!Common::PerfFeatureEnabled(44)) {
                info->resource_usage_known = false;
            }
            // FIX-SGT-119: a stored permutation of the same specialization serves (stored on the
            // left, as a draw's lookup compares). The listing is complete once call_once returned
            // and never changes, so it is read outside the lock.
            const auto stored_perm = [&](const Shader::StageSpecialization& s) -> std::optional<size_t> {
                const auto same = std::ranges::find_if(
                    entry->stored, [&](const auto& stored) { return stored.second == s; });
                return same != entry->stored.end() ? std::optional{same->first} : std::nullopt;
            };
            auto same_stored = entry->in_store ? stored_perm(*spec) : std::nullopt;
            // FEAT-SGT-118: the translation a draw will take, for its compute build ahead.
            std::unique_ptr<Shader::Info> direct_info;
            std::vector<u32> direct_spv;
            bool matched_by_direct = false;
            // A store made before the learned file (PERF-GTS-479) translated this program with
            // every direct path; a draw takes that permutation first, and keeps its direct paths
            // (PERF-GTS-490). So when the learned translation matches none, the record is replayed
            // once more as that store did. In GT7, a kept folder's preparation had learned 298
            // shaders: 251 of 1,466 records of stored programs matched only this way, the bar
            // built their pipelines on a new permutation, and the race built about 120 again.
            if (!same_stored && entry->in_store && KeepDirectTranslations() &&
                std::ranges::any_of(info->buffers, [](const auto& b) { return b.NoDirect(); })) {
                r.spans = std::move(log.spans); // the replay took them
                r.bytes = std::move(log.bytes);
                Shader::DirectLearning::IgnoreLearned every_direct_path;
                std::optional<Shader::StageSpecialization> direct_spec;
                Common::GuestReadLog direct_log;
                if (ReplayManifestRecord(profile, pools, r, code, user_data, direct_info,
                                         direct_spv, direct_spec, direct_log) &&
                    direct_log.misses == 0 && direct_log.next == direct_log.spans.size()) {
                    same_stored = stored_perm(*direct_spec);
                    matched_direct += same_stored.has_value();
                    matched_by_direct = same_stored.has_value();
                }
            }
            if (compute_ahead && r.hw_stage == u32(Shader::HwStage::Compute)) {
                // FEAT-SGT-118: before the duplicate check: equal code is kept once anyway. When
                // the stored permutation matched only with every direct path (FIX-SGT-119), that
                // is the code a draw will take, so the one built.
                std::optional<u64> recipe;
                if (ComputeAheadWanted()) {
                    ++compute_offered;
                    u64 hash = 0;
                    if (compute_queue.Add(
                            matched_by_direct
                                ? ComputePipeline::AheadRecipe(instance, profile, *direct_info,
                                                               direct_spv)
                                : ComputePipeline::AheadRecipe(instance, profile, *info, spv),
                            ComputeAheadWanted, &hash) ||
                        hash != 0) {
                        recipe = hash;
                    }
                }
                compute_records.Note(r.hash, r.spv_xxh, recipe);
            }
            std::unique_lock lk{mutex};
            auto& program = programs[r.hash];
            if (program.next_idx == ~0u) {
                ++in_use; // the game took the program up meanwhile: left alone from here
                continue;
            }
            if (same_stored) {
                recipe_perms.push_back({r.hash, r.spv_xxh, *same_stored});
                ++matched;
                continue;
            }
            if (const auto same = std::ranges::find(program.specs, *spec);
                same != program.specs.end()) {
                recipe_perms.push_back(
                    {r.hash, r.spv_xxh, program.perms[size_t(same - program.specs.begin())]});
                ++duplicate;
                continue;
            }
            size_t perm_idx = 0;
            {
                // The index is reserved under the lookup lock one record at a time, so the stored
                // indices stay dense (a listing stops at a gap of eight) and a translation of the
                // command thread goes past them (stored_perm_end), never over one. A program the
                // game already uses is left alone: its listing was read, its indices are its own.
                std::scoped_lock lookup{lookup_mutex};
                if (program_cache.contains(r.hash)) {
                    program.next_idx = ~0u;
                    ++in_use;
                    continue;
                }
                auto& end = stored_perm_end[r.hash];
                perm_idx = UnoccupiedShaderSlot(r.hash, std::max<size_t>(end, program.next_idx));
                end = perm_idx + 1;
            }
            program.next_idx = u32(perm_idx + 1);
            program.specs.push_back(*spec);
            program.perms.push_back(perm_idx);
            recipe_perms.push_back({r.hash, r.spv_xxh, perm_idx});
            const u64 perm_hash = HashCombine(r.hash, u64{perm_idx});
            unwritten.insert(perm_hash);
            lk.unlock();
            // FIX-SGT-097: outside the lock, the workers write side by side. The metadata is last:
            // it is what says the permutation is stored.
            if (!RegisterShaderBinary(std::move(spv), r.hash, perm_idx, write_now) ||
                !RegisterShaderMeta(*info, spec->fetch_shader_data, *spec, perm_hash, perm_idx,
                                    write_now)) {
                ++failed;
                continue;
            }
            lk.lock();
            unwritten.erase(perm_hash);
            ++stored;
        }
    };
    const u32 count = crew.Threads();
    std::vector<std::thread> threads;
    for (u32 t = 0; t < count; ++t) {
        threads.emplace_back([&work] {
            try {
                work();
            } catch (const std::exception& e) {
                LOG_WARNING(Render_Vulkan, "PERF-GT7-117: pre-translation stopped: {}", e.what());
            }
        });
    }
    crew.Watch(PrecompileHoldsGame, [&](u32 kept) {
        for (auto& thread : threads) Common::MoveThreadToBackground(thread);
        LOG_WARNING(Render_Vulkan,
                    "FIX-SGT-099: the game is no longer held with {} of {} records taken up: "
                    "pre-translation goes on at low priority, {} of its {} threads",
                    g_pretranslate_done.load(), files.size(), kept, count);
    });
    for (auto& thread : threads) {
        thread.join();
    }
    if (!unwritten.empty()) { // FIX-SGT-097: no recipe is mapped to a file that isn't there
        std::erase_if(recipe_perms, [&](const auto& line) {
            return unwritten.contains(HashCombine(line[0], line[2]));
        });
    }
    // FEAT-GTS-470: appended; a later start finds these programs stored and skips them.
    const auto map_records = [](const std::vector<ComputeAheadRecords::Line>& lines) {
        if (lines.empty()) {
            return;
        }
        std::string text;
        for (const auto& [pgm, spv_xxh, perm] : lines) {
            text += fmt::format("{:016x} {:016x} {}\n", pgm, spv_xxh, perm);
        }
        // PERF-SGT-443: into the store's pack.
        Storage::DataBase::Instance().AppendStoreFile(
            "recipe-perms.txt", std::span{reinterpret_cast<const u8*>(text.data()), text.size()});
    };
    // FEAT-SGT-118: the compute records' lines wait for their builds (ComputeAheadRecords).
    auto compute_lines = compute_records.TakeLines(recipe_perms);
    map_records(recipe_perms);
    LOG_WARNING(Render_Vulkan,
                "PERF-GT7-117: {} records in {:.1f} s on {} threads: {} translations stored, {} "
                "for programs already stored or in use, {} duplicates, {} with reads not replayed "
                "as recorded (not stored), {} without local code, {} failed or unusable; {} "
                "programs in use left alone; {} records from other GPUs (FEAT-GTS-470); {} matched "
                "to stored translations, {} of them replayed with every direct path (FIX-SGT-119)",
                files.size(),
                std::chrono::duration<double>(std::chrono::steady_clock::now() - start_time).count(),
                count, stored.load(), already.load(), duplicate.load(), unreplayed.load(),
                no_code.load(), failed.load(), in_use.load(), foreign.load(), matched.load(),
                matched_direct.load());
    // FEAT-SGT-118: the game still held, or nothing more (the queue goes with this function).
    std::unordered_set<u64> compute_built;
    if (compute_ahead && compute_queue.Size() != 0 && !stop.stop_requested() &&
        ComputeAheadWanted()) {
        Common::SetCurrentThreadPriority(Common::ThreadPriority::Normal);
        Common::AllowAllCores();
        compute_built = PrecompileCompute(instance, profile, *pipeline_cache, compute_queue,
                                          compute_offered.load(), stop);
    }
    if (const size_t left = compute_records.DropUnbuilt(compute_lines, compute_built)) {
        LOG_WARNING(Render_Vulkan,
                    "FEAT-SGT-118: {} compute records left unmapped: the next start replays them "
                    "and builds them ahead",
                    left);
    }
    map_records(compute_lines);
}

// PERF-GT7-108: builds one recipe's shader objects and writes them to the SO-009 cache file the
// pipelines read (the same name: the share key with the driver version and device). False when
// the driver refuses it.
static bool BuildPackRecipe(const Instance& instance, const CompilePack::Recipe& recipe,
                            const std::filesystem::path& cache_file) {
    if (Common::BindlessOn()) {
        return false; // FEAT-SGT-082: recipes hold stage sets, not the heap
    }
    const vk::Device device = instance.GetDevice();
    std::array<vk::DescriptorSetLayout, Shader::Backend::MaxDescriptorSets> layouts{};
    std::vector<vk::UniqueDescriptorSetLayout> owned;
    if (recipe.sets.size() > layouts.size()) {
        return false;
    }
    for (size_t set = 0; set < recipe.sets.size(); ++set) {
        std::vector<vk::DescriptorSetLayoutBinding> bindings;
        for (const auto& b : recipe.sets[set].bindings) {
            bindings.push_back({b.binding, static_cast<vk::DescriptorType>(b.type), b.count,
                                vk::ShaderStageFlags{b.stages}, nullptr});
        }
        auto [result, layout] = device.createDescriptorSetLayoutUnique(
            vk::DescriptorSetLayoutCreateInfo{
                .flags = vk::DescriptorSetLayoutCreateFlags{recipe.sets[set].flags},
                .bindingCount = static_cast<u32>(bindings.size()),
                .pBindings = bindings.data(),
            });
        if (result != vk::Result::eSuccess) {
            return false;
        }
        layouts[set] = *layout;
        owned.push_back(std::move(layout));
    }
    const vk::PushConstantRange push_constants = {
        .stageFlags = vk::ShaderStageFlags{recipe.push_stages},
        .offset = 0,
        .size = recipe.push_size,
    };
    const vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo subgroup_size = {
        .requiredSubgroupSize = 64,
    };
    const vk::ShaderStageFlags sized_stages = instance.RequiredSubgroupSizeStages();
    std::vector<vk::ShaderCreateInfoEXT> infos;
    for (const auto& stage : recipe.stages) {
        const auto bit = static_cast<vk::ShaderStageFlagBits>(stage.stage);
        infos.push_back(vk::ShaderCreateInfoEXT{
            .pNext = instance.IsSubgroupSize64Supported() && (sized_stages & bit) ? &subgroup_size
                                                                                  : nullptr,
            .flags = vk::ShaderCreateFlagsEXT{recipe.flags},
            .stage = bit,
            .nextStage = vk::ShaderStageFlags{stage.next},
            .codeType = vk::ShaderCodeTypeEXT::eSpirv,
            .codeSize = stage.code.size() * sizeof(u32),
            .pCode = stage.code.data(),
            .pName = "main",
            .setLayoutCount = static_cast<u32>(recipe.sets.size()),
            .pSetLayouts = layouts.data(),
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &push_constants,
        });
    }
    std::vector<VkShaderEXT> created(infos.size());
    const VkResult result = VULKAN_HPP_DEFAULT_DISPATCHER.vkCreateShadersEXT(
        device, static_cast<u32>(infos.size()),
        reinterpret_cast<const VkShaderCreateInfoEXT*>(infos.data()), nullptr, created.data());
    bool ok = result == VK_SUCCESS;
    std::vector<std::vector<u8>> binaries;
    for (const VkShaderEXT shader : created) {
        if (ok) {
            size_t size = 0;
            ok = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetShaderBinaryDataEXT(device, shader, &size,
                                                                       nullptr) == VK_SUCCESS &&
                 size != 0;
            auto& data = binaries.emplace_back(size);
            ok = ok && VULKAN_HPP_DEFAULT_DISPATCHER.vkGetShaderBinaryDataEXT(
                           device, shader, &size, data.data()) == VK_SUCCESS;
        }
    }
    for (const VkShaderEXT shader : created) {
        if (shader) {
            VULKAN_HPP_DEFAULT_DISPATCHER.vkDestroyShaderEXT(device, shader, nullptr);
        }
    }
    if (!ok) {
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(cache_file.parent_path(), ec);
    auto temporary = cache_file;
    temporary += fmt::format(".pack{}", std::hash<std::thread::id>{}(std::this_thread::get_id()));
    if (std::FILE* file = std::fopen(temporary.string().c_str(), "wb")) {
        ok = WriteShaderObjectBinaries(file, binaries);
        ok = std::fclose(file) == 0 && ok;
    } else {
        ok = false;
    }
    if (ok) {
        std::filesystem::rename(temporary, cache_file, ec);
        ok = !ec;
    }
    if (!ok) {
        std::filesystem::remove(temporary, ec);
    }
    return ok;
}

// PERF-GT7-108: replays one library recipe into the driver's VkPipelineCache (kept on disk at
// exit). 1: compiled, 2: the driver had it (created in under 10 ms), 0: refused, -1: not
// decodable (an older format).
static int BuildPackLibrary(const Instance& instance, vk::PipelineCache cache,
                            const std::vector<u8>& raw) {
    if (Common::BindlessOn()) {
        return -1; // FEAT-SGT-082
    }
    CompilePack::LibraryReplay r;
    if (!CompilePack::DeserializeLibrary(raw, r)) {
        return -1;
    }
    const vk::Device device = instance.GetDevice();
    std::vector<vk::UniqueShaderModule> modules;
    std::vector<VkPipelineShaderStageCreateInfo> stages;
    std::vector<VkPipelineShaderStageRequiredSubgroupSizeCreateInfo> subgroups(r.stages.size());
    stages.reserve(r.stages.size());
    const VkSpecializationInfo* spec = nullptr;
    for (const auto& [bit, code] : r.stages) {
        auto [result, module] = device.createShaderModuleUnique(vk::ShaderModuleCreateInfo{
            .codeSize = code.size() * sizeof(u32),
            .pCode = code.data(),
        });
        if (result != vk::Result::eSuccess) {
            return 0;
        }
        RememberModuleHash(*module, code); // FIX-SGT-192
        const size_t index = stages.size();
        subgroups[index] = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO,
            .requiredSubgroupSize = r.subgroups[index],
        };
        stages.push_back(VkPipelineShaderStageCreateInfo{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .pNext = r.subgroups[index] ? &subgroups[index] : nullptr, // AMD-301
            .stage = bit,
            .module = *module,
            .pName = "main",
            .pSpecializationInfo = spec,
        });
        modules.push_back(std::move(module));
    }
    std::array<VkDescriptorSetLayout, Shader::Backend::MaxDescriptorSets> sets{};
    std::vector<vk::UniqueDescriptorSetLayout> owned;
    if (r.layout.sets.size() > sets.size()) {
        return 0;
    }
    for (size_t s = 0; s < r.layout.sets.size(); ++s) {
        if (!r.layout.sets[s]) {
            continue;
        }
        std::vector<vk::DescriptorSetLayoutBinding> bindings;
        for (const auto& b : r.layout.sets[s]->bindings) {
            bindings.push_back({b.binding, static_cast<vk::DescriptorType>(b.type), b.count,
                                vk::ShaderStageFlags{b.stages}, nullptr});
        }
        auto [result, layout] = device.createDescriptorSetLayoutUnique(vk::DescriptorSetLayoutCreateInfo{
            .flags = vk::DescriptorSetLayoutCreateFlags{r.layout.sets[s]->flags},
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        });
        if (result != vk::Result::eSuccess) {
            return 0;
        }
        sets[s] = *layout;
        owned.push_back(std::move(layout));
    }
    const vk::PushConstantRange push = {
        .stageFlags = vk::ShaderStageFlags{r.layout.push_stages},
        .offset = 0,
        .size = r.layout.push_size,
    };
    auto [layout_result, pipeline_layout] =
        device.createPipelineLayoutUnique(vk::PipelineLayoutCreateInfo{
            .flags = vk::PipelineLayoutCreateFlags{r.layout.flags},
            .setLayoutCount = static_cast<u32>(r.layout.sets.size()),
            .pSetLayouts = reinterpret_cast<const vk::DescriptorSetLayout*>(sets.data()),
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &push,
        });
    if (layout_result != vk::Result::eSuccess) {
        return 0;
    }
    r.rendering.colorAttachmentCount = static_cast<u32>(r.color_formats.size());
    r.rendering.pColorAttachmentFormats = r.color_formats.data();
    r.library.pNext = &r.rendering;
    if (r.sample_counts) {
        r.sample_counts->colorAttachmentCount = static_cast<u32>(r.color_samples.size());
        r.sample_counts->pColorAttachmentSamples = r.color_samples.data();
        r.rendering.pNext = &*r.sample_counts;
    }
    if (r.vertex_input) {
        r.vertex_input->vertexBindingDescriptionCount = static_cast<u32>(r.vertex_bindings.size());
        r.vertex_input->pVertexBindingDescriptions = r.vertex_bindings.data();
        r.vertex_input->vertexAttributeDescriptionCount = static_cast<u32>(r.vertex_attributes.size());
        r.vertex_input->pVertexAttributeDescriptions = r.vertex_attributes.data();
    }
    if (r.viewport && r.clip_control) {
        r.viewport->pNext = &*r.clip_control;
    }
    if (r.raster) {
        const void* head = nullptr;
        for (auto it = r.raster_order.rbegin(); it != r.raster_order.rend(); ++it) {
            if (*it == 1) {
                r.provoking.pNext = head;
                head = &r.provoking;
            } else {
                r.depth_clip.pNext = head;
                head = &r.depth_clip;
            }
        }
        r.raster->pNext = head;
    }
    if (r.multisample) {
        r.multisample->pSampleMask = r.sample_mask.empty() ? nullptr : r.sample_mask.data();
    }
    if (r.color_blend) {
        r.color_blend->attachmentCount = static_cast<u32>(r.blend_attachments.size());
        r.color_blend->pAttachments = r.blend_attachments.data();
    }
    if (r.dynamic) {
        r.dynamic->dynamicStateCount = static_cast<u32>(r.dynamic_states.size());
        r.dynamic->pDynamicStates = r.dynamic_states.data();
    }
    const VkGraphicsPipelineCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = &r.library,
        .flags = r.flags,
        .stageCount = static_cast<u32>(stages.size()),
        .pStages = stages.data(),
        .pVertexInputState = r.vertex_input ? &*r.vertex_input : nullptr,
        .pInputAssemblyState = r.input_assembly ? &*r.input_assembly : nullptr,
        .pTessellationState = r.tessellation ? &*r.tessellation : nullptr,
        .pViewportState = r.viewport ? &*r.viewport : nullptr,
        .pRasterizationState = r.raster ? &*r.raster : nullptr,
        .pMultisampleState = r.multisample ? &*r.multisample : nullptr,
        .pDepthStencilState = r.depth_stencil ? &*r.depth_stencil : nullptr,
        .pColorBlendState = r.color_blend ? &*r.color_blend : nullptr,
        .pDynamicState = r.dynamic ? &*r.dynamic : nullptr,
        .layout = *pipeline_layout,
        .basePipelineIndex = -1,
    };
    const auto start = std::chrono::steady_clock::now();
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkResult result;
    // FIX-SGT-192: where the binary store keeps every pipeline, the recipe's library goes there,
    // not into the driver cache; a stored one is "already in the cache" without loading it.
    if (PipelineBinaryStore::StoresEverything(instance)) {
        const vk::GraphicsPipelineCreateInfo& wrapped =
            reinterpret_cast<const vk::GraphicsPipelineCreateInfo&>(info);
        if (PipelineBinaryStore::Stored(instance, device, wrapped)) return 2;
        auto made = PipelineBinaryStore::CreateGraphics(instance, device, cache, wrapped);
        result = static_cast<VkResult>(made.result);
        pipeline = made.value;
    } else {
        result = VULKAN_HPP_DEFAULT_DISPATCHER.vkCreateGraphicsPipelines(
            device, static_cast<VkPipelineCache>(cache), 1, &info, nullptr, &pipeline);
    }
    const double ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    if (pipeline) {
        VULKAN_HPP_DEFAULT_DISPATCHER.vkDestroyPipeline(device, pipeline, nullptr);
    }
    if (result != VK_SUCCESS) {
        return 0;
    }
    return ms < 10.0 ? 2 : 1;
}

void PipelineCache::CompilePackShaders(std::stop_token stop) {
    Common::SetCurrentThreadName("shadGT:CompilePack");
    const auto cache_dir = Common::FS::GetUserPath(Common::FS::PathType::CacheDir);
    const auto dir = CompilePack::Dir(cache_dir,
                                      Common::Singleton<Common::ElfInfo>::Instance()->GameSerial(),
                                      instance.GetVendorID(), instance.GetDeviceID());
    std::vector<std::filesystem::path> files;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (entry.path().extension() == ".pack") {
            files.push_back(entry.path());
        }
    }
    if (files.empty()) {
        LOG_WARNING(Render_Vulkan, "PERF-GT7-108: no compile pack in {}", dir.string());
        return;
    }
    CompilePack::g_done.store(0, std::memory_order_relaxed);
    CompilePack::g_total.store(static_cast<u32>(files.size()), std::memory_order_relaxed);
    CompilePack::g_running.store(true, std::memory_order_release);
    const auto start = std::chrono::steady_clock::now();
    std::atomic<size_t> next{0};
    std::atomic<u32> built{0}, cached{0}, failed{0}, libraries{0};
    const u32 cores = std::max(2u, std::thread::hardware_concurrency());
    const u32 workers = std::clamp(cores - 2, 1u, 14u);
    std::vector<std::thread> pool;
    for (u32 w = 0; w < workers; ++w) {
        pool.emplace_back([&, w] {
            Common::SetCurrentThreadName(fmt::format("shadGT:CompilePack{}", w).c_str());
            Common::AllowAllCores(); // FIX-GT7-107: every core but the owners'
            Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
            while (!stop.stop_requested()) {
                // FIX-GT7-109: paused while the game is in play (a race).
                while (g_game_in_play.load(std::memory_order_relaxed) && !stop.stop_requested()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds{100});
                }
                const size_t index = next.fetch_add(1, std::memory_order_relaxed);
                if (index >= files.size()) {
                    break;
                }
                CompilePack::Recipe recipe;
                if (files[index].filename().string().starts_with("lib-")) {
                    std::vector<u8> raw;
                    const bool readable = CompilePack::ReadLibraryFile(files[index], raw);
                    const int outcome =
                        readable ? BuildPackLibrary(instance, *pipeline_cache, raw) : 0;
                    if (!readable || outcome < 0) {
                        std::error_code remove_ec; // an older format or damaged: kept again when built
                        std::filesystem::remove(files[index], remove_ec);
                    }
                    (outcome == 1 ? built : outcome == 2 ? cached : failed)++;
                    ++libraries;
                } else if (!CompilePack::Read(files[index], recipe)) {
                    ++failed;
                    std::error_code remove_ec; // an older format or damaged: kept again when built
                    std::filesystem::remove(files[index], remove_ec);
                } else {
                    // The SO-009 file name as GraphicsPipeline makes it: the share key with the
                    // driver's shader binary UUID and version, then its version and device.
                    const auto& binary_properties = instance.ShaderObjectProperties();
                    const u64 binary_key = XXH3_64bits_withSeed(
                        binary_properties.shaderBinaryUUID.data(),
                        binary_properties.shaderBinaryUUID.size(),
                        recipe.key ^ u64(binary_properties.shaderBinaryVersion));
                    const auto cache_file =
                        cache_dir / "shader_objects" /
                        fmt::format("{:016x}.bin", binary_key ^
                                                       (u64(instance.GetDriverVersion()) << 32) ^
                                                       instance.GetDeviceID());
                    std::error_code exists_ec;
                    if (std::filesystem::exists(cache_file, exists_ec)) {
                        ++cached;
                    } else if (BuildPackRecipe(instance, recipe, cache_file)) {
                        ++built;
                    } else {
                        ++failed;
                    }
                }
                const u32 done = CompilePack::g_done.fetch_add(1, std::memory_order_relaxed) + 1;
                if (done % 500 == 0) {
                    LOG_INFO(Render_Vulkan, "PERF-GT7-108: compile pack {} of {}", done,
                             files.size());
                }
            }
        });
    }
    for (auto& thread : pool) {
        thread.join();
    }
    CompilePack::g_running.store(false, std::memory_order_release);
    if (libraries.load() != 0) {
        // The libraries are in the driver's cache: the GPU thread's next MaybeSaveDriverCache
        // writes it to disk (SaveDriverCache from here would race it for the writer thread).
        driver_cache_save_requested.store(true, std::memory_order_release);
    }
    LOG_WARNING(Render_Vulkan,
                "PERF-GT7-108: compile pack of {} recipes ({} of them pipeline libraries): {} "
                "compiled, {} already in the cache, {} failed, in {:.1f} s on {} threads{}",
                files.size(), libraries.load(), built.load(), cached.load(), failed.load(),
                std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(),
                workers, stop.stop_requested() ? " (stopped)" : "");
}

} // namespace Vulkan
