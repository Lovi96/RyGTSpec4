// REFACTOR-SGT-308: PipelineCache's program lookup, specializations and shader patches, moved from vk_pipeline_cache.cpp.
#include "video_core/renderer_vulkan/vk_pipeline_cache_internal.h"

namespace Vulkan {


static bool ReadAheadNewShadersEnabled() {
#ifndef RYTY_GPU
    return true;
#else
    static const bool enabled = [] {
        const char* value = std::getenv("SHADGT_READ_AHEAD_NEW_SHADERS");
        return value && value[0] == '1' && value[1] == '\0';
    }();
    return enabled;
#endif
}

#ifndef NDEBUG
bool IsWatchedShader(u64 hash) {
    static const std::vector<u64> watched = [] {
        // The Nurburgring grass: vertex generator, blade generator, and the pass before them.
        // DIAG-039: the dealership shader whose buffer V#s read as float constants.
        std::vector<u64> hashes{0xab6a2d10, 0xaa3822a3, 0x766d0f18, 0xae32f77f};
        if (const char* env = Common::DiagEnv("SHADGT_WATCH_SHADERS"); env && *env) {
            hashes.clear();
            const std::string list{env};
            for (size_t start = 0; start < list.size();) {
                const size_t end = std::min(list.find(',', start), list.size());
                hashes.push_back(std::stoull(list.substr(start, end - start), nullptr, 16));
                start = end + 1;
            }
        }
        return hashes;
    }();
    return std::ranges::find(watched, hash) != watched.end();
}
#else
// FIX-017: these shaders must retain the per-use buffer freshness path in Release.
// The diagnostic environment override is available only in Debug.
bool IsWatchedShader(u64 hash) {
    return hash == 0xab6a2d10 || hash == 0xaa3822a3 ||
           hash == 0x766d0f18 || hash == 0xae32f77f;
}
#endif

std::optional<PipelineCache::Result> PipelineCache::TryLegacyProgram(
    HwStage hw_stage, const Shader::ShaderParams& params, const Shader::RuntimeInfo& runtime_info,
    Shader::Backend::Bindings& binding) {
    auto& store = Storage::DataBase::Legacy();
    auto [it, is_new] = legacy_programs.try_emplace(params.hash);
    if (is_new) {
        it.value() = std::make_unique<Program>();
        // Like ApplyStoredListing, without its bookkeeping of this store's indices.
        auto listing = ReadStoredListing(params.hash, store);
        for (auto& entry : listing.entries) {
            if (!entry.has_spv) {
                continue;
            }
            auto info = std::make_unique<Shader::Info>();
            Shader::StageSpecialization spec{};
            spec.info = info.get();
            size_t stored_idx{};
            Serialization::Archive ar{std::move(entry.meta)};
            bool valid = false;
            try {
                Common::RecoverableScope recoverable;
                valid = ar.SizeBytes() >= 24 && LoadShaderMeta(ar, *info, spec, stored_idx);
            } catch (const Common::RecoverableFailure&) {
                valid = false;
            }
            if (!valid || stored_idx != entry.perm_idx || info->pgm_hash != params.hash ||
                std::ranges::any_of(info->buffers, [](const auto& buffer) {
                    return buffer.buffer_type == Shader::BufferType::DirectTable;
                })) {
                continue;
            }
            info->uses_direct = false; // the byte was padding in old metas
            it.value()->InsertPermut({}, std::move(spec), std::move(info), entry.perm_idx);
            it.value()->modules[entry.perm_idx].stored = true;
        }
#ifndef NDEBUG
        ++legacy_stats.programs;
#endif
    }
    auto& program = *it.value();
    for (size_t perm_idx = 0; perm_idx < program.modules.size(); ++perm_idx) {
        auto& permutation = program.modules[perm_idx];
        if (!permutation.info) {
            continue;
        }
        auto& info = *permutation.info;
        info.pgm_base = params.Base();
        info.user_data = params.user_data;
        info.RefreshFlatBuf();
        const auto spec = Shader::StageSpecialization(info, runtime_info, profile, binding);
        if (permutation.spec != spec) {
            static std::atomic<u32> logged{};
            if (logged++ < 40) {
                u32 index{};
                const char* reason = permutation.spec.FirstDifference(spec, index);
                LOG_WARNING(Render_Vulkan, "D10: old translation {} of {}_{:#x} differs: {}[{}]",
                            perm_idx, hw_stage, params.hash, reason ? reason : "none", index);
            }
            continue;
        }
        if (!info.attribute_flags_known && IsTessEmulatedDraw()) {
            continue; // FIX-012 would store it again: left to the new translation
        }
        if (permutation.stored) {
            permutation.stored = false;
            permutation.module = LoadStoredModule(params.hash, perm_idx, store);
            permutation.reloadable = static_cast<bool>(permutation.module); // FIX-SGT-396
            if (!permutation.module) {
                permutation.info.reset();
                continue;
            }
        }
        info.AddBindings(binding);
        if (auto& fetch = permutation.spec.fetch_shader_data; !fetch.Empty()) {
            S().fetch_shader = &fetch;
        }
#ifndef NDEBUG
        ++legacy_stats.draws;
#endif
        ReportLegacy();
        // Its own pipeline keys: the module hashes of old translations differ from new ones.
        constexpr u64 LegacyTag = 0x4c45474143590000ULL;
        return std::make_tuple(&info, permutation.module,
                               HashCombine(params.hash, perm_idx) ^ LegacyTag);
    }
    return std::nullopt;
}

void PipelineCache::ReportLegacy() {
#ifndef NDEBUG
    const auto now = std::chrono::steady_clock::now();
    if (now - legacy_stats.since < std::chrono::seconds{2}) {
        return;
    }
    LOG_WARNING(Render_Vulkan,
                "D10: old-renderer shaders in 2 s: {} stage lookups used one, {} new translations "
                "queued for them, {} pipelines of old shaders, {} misses without one ({} programs "
                "read from the old store); pipelines not built yet: {} drawn with old shaders, "
                "{} old ones not built either, {} without old shaders",
                legacy_stats.draws, legacy_stats.queued, legacy_stats.pipelines,
                legacy_stats.no_legacy, legacy_stats.programs, legacy_stats.fallback_ok,
                legacy_stats.fallback_unbuilt, legacy_stats.fallback_none);
    const u64 programs = legacy_stats.programs;
    legacy_stats = {};
    legacy_stats.programs = programs;
    legacy_stats.since = now;
#endif
}

PipelineCache::Result PipelineCache::GetProgramForJob(HwStage hw_stage,
                                                      const Shader::ShaderParams& params,
                                                      const Shader::RuntimeInfo& runtime_info,
                                                      Shader::Backend::Bindings& binding) {
    // NAT-031: GetProgram for a game job thread (shared lock): only the programs and
    // permutations the threads above made are matched, in this thread's own copies of their
    // infos; nothing is created, loaded, harvested or remembered.
    const auto none = [] { return std::make_tuple(nullptr, vk::ShaderModule{}, u64{0}); };
    const auto it_pgm = program_cache.find(params.hash);
    if (it_pgm == program_cache.end() || !else_scope_checked.contains(params.hash)) {
        S().lookup_miss = "program not used yet";
        return none();
    }
    const Program& program = *it_pgm->second;
    bool tess_checked = false;
    // The permutation the last search found first (R7), then all of them in order.
    const size_t first = program.last_match;
    for (size_t step = 0; step <= program.modules.size(); ++step) {
        const size_t perm_idx = step == 0 ? first : step - 1;
        if (perm_idx >= program.modules.size() || (step != 0 && perm_idx == first)) {
            continue;
        }
        const auto& permutation = program.modules[perm_idx];
        if (!permutation.info) {
            continue;
        }
        auto& info = MatchInfo(*permutation.info);
        info.pgm_base = params.Base();
        info.user_data = params.user_data;
        info.RefreshFlatBuf();
        if (hw_stage == HwStage::Hull && !tess_checked) {
            tess_checked = true; // FIX-058, as GetProgram
            if (!SaneTessConstants(info, liverpool, false)) {
                S().lookup_miss = "hull constants";
                return none();
            }
        }
        if (permutation.spec != Shader::StageSpecialization(info, runtime_info, profile, binding)) {
            continue;
        }
        if (permutation.stored) {
            S().lookup_miss = "stored translation not loaded";
            return none();
        }
        if (!info.attribute_flags_known && IsTessEmulatedDraw()) {
            S().lookup_miss = "rect/quad list attribute flags";
            return none();
        }
        info.AddBindings(binding);
        if (const auto& fetch = permutation.spec.fetch_shader_data; !fetch.Empty()) {
            S().fetch_shader = const_cast<Shader::Gcn::FetchShaderData*>(&fetch);
        }
        return std::make_tuple(&info, permutation.module, HashCombine(params.hash, perm_idx));
    }
    S().lookup_miss = hw_stage == HwStage::Fragment ? "no fragment translation for these inputs"
                      : hw_stage == HwStage::Vertex ? "no vertex translation for these inputs"
                                                     : "no translation for these inputs";
    return none();
}

static void ReportRejectedSpecialization(const Shader::Info& info,
                                         const Common::RecoverableFailure& error) {
    static thread_local std::unordered_set<u64> reported;
    if (reported.insert(info.pgm_hash).second) {
        LOG_WARNING(Render_Vulkan,
                    "SHADER-CANDIDATE-REJECT: shader {:#x}: {}; trying other cached "
                    "permutations or a fresh translation",
                    info.pgm_hash, error.what());
    }
}

// A cached permutation can describe a different fetch-shader layout from the current draw.
// Reject only that candidate; a later permutation or a fresh translation can still be valid.
static std::optional<Shader::StageSpecialization> TryMatchingSpecialization(
    const Shader::Info& info, const Shader::RuntimeInfo& runtime_info,
    const Shader::Profile& profile, Shader::Backend::Bindings binding) {
    try {
        return std::optional<Shader::StageSpecialization>{std::in_place, info, runtime_info,
                                                          profile, binding};
    } catch (const Common::RecoverableFailure& error) {
        ReportRejectedSpecialization(info, error);
        return std::nullopt;
    }
}

static bool MatchesLastSpecialization(const Shader::StageSpecialization& stored,
                                      const Shader::Info& info, const Shader::RuntimeInfo& runtime,
                                      const Shader::Profile& profile, Shader::Backend::Bindings binding) {
    static const bool direct = [] {
        const char* value = std::getenv("SHADGT_VERTEX_MATCH"); // PERF-SGT-230
        return !(value && std::strcmp(value, "0") == 0);
    }();
    if (direct && info.sw_stage == Shader::SwStage::Vertex && info.has_fetch_shader && info.images.empty() &&
        info.fmasks.empty() && info.samplers.empty()) {
        try {
            return stored.MatchesBufferVertex(info, runtime, binding);
        } catch (const Common::RecoverableFailure& error) {
            ReportRejectedSpecialization(info, error);
            return false;
        }
    }
    const auto spec = TryMatchingSpecialization(info, runtime, profile, binding);
    return spec && stored == *spec;
}

namespace {
int SpecFastMode() {
    static const int mode = [] {
        const char* env = std::getenv("SHADGT_SPEC_FAST");
        return env && *env ? std::clamp(env[0] - '0', 0, 2) : 1;
    }();
    return mode;
}
void RecordSpecInputs(Program::Module& module, const Shader::Info& info,
                      const Shader::RuntimeInfo& runtime, const Shader::Backend::Bindings& start) {
    if (!Shader::StageSpecialization::Packable(info)) return;
    thread_local Shader::Gcn::FetchShaderData fetch;
    module.inputs.words.clear();
    Shader::StageSpecialization::PackInputs(info, module.inputs.words, fetch);
    module.inputs.runtime_info = runtime;
    module.inputs.start = start;
    module.inputs.valid = true;
}
// FEAT-SGT-079 (free57): the same-search skip and its check, each its own switch, off by default.
bool EnvOne(const char* name) {
    const char* env = std::getenv(name);
    return env && env[0] == '1';
}
/// PERF-SGT-467: whether the translation a stage matched last still fits this draw. The draw's
/// user data is flattened into that translation's own info and compared with what it was made
/// for. Reads and writes only `permutation` and its arguments: no table of the pipeline cache and
/// no per-draw slot, so the test does not depend on the other stages of the draw.
bool LastMatchHolds(Shader::HwStage hw_stage, Program::Module& permutation,
                    const Shader::ShaderParams& params, const Shader::RuntimeInfo& runtime_info,
                    const Shader::Profile& profile, const Shader::Backend::Bindings& binding) {
    NoteSearch(hw_stage, SearchLastTried); // DIAG-SGT-024
    auto& info = *permutation.info;
    info.pgm_base = params.Base();
    info.user_data = params.user_data;
    {
        Common::PhaseTimer flat_timer{Common::Phase::SelFlatten};
        const Native::LockTime::SelScope sel_part{Native::LockTime::SelWalk}; // FEAT-SGT-079 (free56)
        info.RefreshFlatBuf();
    }
    const Native::LockTime::SelScope sel_compare{Native::LockTime::SelCompare}; // free56: the rest is the compare
    const int fast_mode = SpecFastMode();
    bool packed_match = false;
    if (fast_mode && permutation.inputs.valid &&
        Shader::StageSpecialization::Packable(info) &&
        permutation.inputs.start == binding && permutation.inputs.runtime_info == runtime_info) {
        static const bool compare_fragment_inputs = [] {
            const char* setting = std::getenv("SHADGT_COMPARE_FRAGMENT_INPUTS"); // PERF-SGT-229
            return !(setting && std::string_view(setting) == "0");
        }();
        if (compare_fragment_inputs && info.sw_stage == SwStage::Fragment) {
            packed_match = Shader::StageSpecialization::MatchesFragmentInputs(
                info, permutation.inputs.words, permutation.spec.fetch_shader_data);
        } else {
            thread_local std::vector<u64> words;
            thread_local Shader::Gcn::FetchShaderData fetch;
            words.clear();
            Shader::StageSpecialization::PackInputs(info, words, fetch);
            packed_match = words == permutation.inputs.words &&
                           fetch == permutation.spec.fetch_shader_data;
        }
    }
    bool matched = packed_match && fast_mode == 1;
    if (matched) NoteSearch(hw_stage, SearchLastPacked); // DIAG-SGT-024
    if (!matched) {
        Common::PhaseTimer spec_timer{Common::Phase::SelSpec};
        matched = MatchesLastSpecialization(permutation.spec, info, runtime_info, profile, binding);
        if (matched) NoteSearch(hw_stage, SearchLastSpec); // DIAG-SGT-024
        if (packed_match && !matched) {
            LOG_ERROR(Render_Vulkan, "PERF-GT7-058 packed specialization mismatch: {:#x}", params.hash);
        }
        if (matched && fast_mode) RecordSpecInputs(permutation, info, runtime_info, binding);
    }
    return matched;
}
} // namespace

PipelineCache::Result PipelineCache::GetProgram(HwStage hw_stage, SwStage sw_stage,
                                                const Shader::ShaderParams& params,
                                                Shader::Backend::Bindings& binding) {
    // Cached shader matching also parses guest fetch shaders. Unlike CompileModule, that
    // path used to be outside a recovery scope: a transient invalid draw in the gift-car
    // scene stopped the entire game. Leave the shader unmatched and retry on a later draw.
    const auto original_binding = binding;
    const Native::LockTime::SelScope sel_part{Native::LockTime::SelProgram}; // FEAT-SGT-079 (free56)
    try {
        Common::RecoverableScope recoverable;
        return GetProgramImpl(hw_stage, sw_stage, params, binding);
    } catch (const std::bad_alloc&) {
        binding = original_binding;
        S().fetch_shader = nullptr;
        ReportShaderAllocationFailure(hw_stage, params.hash, params.Base(), params.code.size(),
                                      "shader lookup or snapshot");
        return std::make_tuple(nullptr, vk::ShaderModule{}, u64{0});
    } catch (const Common::RecoverableFailure& error) {
        binding = original_binding;
        S().fetch_shader = nullptr;
        static thread_local std::unordered_map<u64, u64> failures;
        auto& count = failures[HashCombine(params.hash, u64(hw_stage))];
        ++count;
        if (count <= 3 || std::has_single_bit(count)) {
            LOG_WARNING(Render_Vulkan,
                        "SHADER-STATE-SKIP: {} shader {:#x} at {:#x}: {}; draw skipped, "
                        "state will be retried ({} occurrences)",
                        hw_stage, params.hash, params.Base(), error.what(), count);
        }
        return std::make_tuple(nullptr, vk::ShaderModule{}, u64{0});
    }
}

PipelineCache::Result PipelineCache::GetProgramImpl(HwStage hw_stage, SwStage sw_stage,
                                                    const Shader::ShaderParams& params,
                                                    Shader::Backend::Bindings& binding) {
    // SHD-002: a stage's bindings start where its own descriptor set does, whatever the stages
    // before it bound.
    binding = Shader::Backend::StageStart(u32(sw_stage));
    std::optional<Native::LockTime::SelScope> sel_runtime{std::in_place, Native::LockTime::SelRuntime}; // free57
    auto runtime_info = BuildRuntimeInfo(hw_stage, sw_stage);
    sel_runtime.reset();
    if (t_lookup_only) {
        return GetProgramForJob(hw_stage, params, runtime_info, binding); // NAT-031
    }
    // FEAT-SGT-079 (free57, SHADGT_GC_SAME_SKIP=1): the stage's search the same as its last one that matched (the same
    // program, permutation count, program table and runtime info; the start bindings are the stage's own): the
    // search's own setup below (program lookup, listings, translator-fix checks, translation jobs, memo) would come
    // to R7's test of the same permutation, which is made here at once. Vertex and fragment stages only, not a
    // read-ahead state's tessellation-emulated draw, nor with the old translations or translation jobs of the program
    // running. Its R7 test failing goes on below without testing it again. The runtime info is still built: it is
    // compared, not its registers (NOT tracked by range).
    static const bool same_skip = EnvOne("SHADGT_GC_SAME_SKIP");
    static const bool same_check = EnvOne("SHADGT_GC_SAME_CHECK");
    static thread_local bool t_same_inner = false; // the check's own full search
    static const bool same_own_ahead = [] { // as own_ahead_match below
        const char* value = std::getenv("SHADGT_READ_AHEAD_OWN_MATCH");
        return !(value && value[0] == '0');
    }();
    static const bool same_r7 = Common::PerfFeatureEnabled(133); // R7 tries the last match first
    const bool same_ahead = same_own_ahead && regs_override != nullptr;
    bool same_r7_failed = false;
    if (same_skip && !t_same_inner) {
        namespace LT = Native::LockTime;
        auto& last = S().last_search[u32(sw_stage)][same_ahead ? 1 : 0];
        const bool eligible = same_r7 && (sw_stage == SwStage::Vertex || sw_stage == SwStage::Fragment) &&
                              (hw_stage == HwStage::Vertex || hw_stage == HwStage::Fragment) && !force_legacy;
        LT::SkipKind kind = LT::SameHit;
        if (!eligible) kind = LT::SameIneligible;
        else if (!last.valid) kind = LT::SameNoRecord;
        else if (last.hash != params.hash) kind = LT::SameHash;
        else if (last.table != program_table_gen.load(std::memory_order_relaxed)) kind = LT::SameTable;
        else if (last.program->modules.size() != last.modules || last.perm >= last.modules ||
                 !last.program->modules[last.perm].info || last.program->modules[last.perm].stored ||
                 !last.program->modules[last.perm].info->attribute_flags_known ||
                 last.program->SearchLastMatch(same_ahead) != last.perm) kind = LT::SameModules;
        else if (!translate_jobs.empty() && translate_jobs.contains(params.hash)) kind = LT::SameJobs;
        else if (!(last.runtime_info == runtime_info)) kind = LT::SameRuntime;
        if (kind == LT::SameHit) {
            auto& permutation = last.program->modules[last.perm];
            if (!LastMatchHolds(hw_stage, permutation, params, runtime_info, profile, binding)) {
                kind = LT::SameLastFailed;
                same_r7_failed = true;
            }
        }
        LT::SkipCount(kind);
        if (kind == LT::SameHit) {
            auto& permutation = last.program->modules[last.perm];
            auto& info = *permutation.info;
            const auto start = binding;
            info.AddBindings(binding);
            if (auto& fetch = permutation.spec.fetch_shader_data; !fetch.Empty()) {
                S().fetch_shader = &fetch;
            }
            const Result hit{&info, permutation.module, HashCombine(params.hash, last.perm)};
            if (!same_check) return hit;
            // SHADGT_GC_SAME_CHECK=1: the full search as well; its answer is taken, a different one counted.
            const auto hit_binding = binding;
            binding = start;
            t_same_inner = true;
            Result full;
            try {
                full = GetProgramImpl(hw_stage, sw_stage, params, binding);
            } catch (...) {
                t_same_inner = false;
                throw;
            }
            t_same_inner = false;
            LT::SkipCount(LT::SameChecked);
            if (std::get<0>(full) != std::get<0>(hit) || std::get<1>(full) != std::get<1>(hit) ||
                std::get<2>(full) != std::get<2>(hit) || !(binding == hit_binding)) {
                LT::SkipCount(LT::SameDisagree);
                static std::atomic<u32> logged{0};
                if (logged.fetch_add(1, std::memory_order_relaxed) < 8) {
                    LOG_ERROR(Render_Vulkan, "FEAT-SGT-079 free57 same-search skip DISAGREES: {} {:#x}: skip took "
                              "permutation {}, the full search {:#x}", hw_stage, params.hash, last.perm,
                              std::get<2>(full));
                }
            }
            return full;
        }
    }
    // FEAT-SGT-079 (free57): what this search found, for the next one of the stage (SHADGT_GC_SAME_SKIP).
    const auto note_same = [&](Program* program, size_t perm) {
        if (!same_skip || t_same_inner) return;
        auto& last = S().last_search[u32(sw_stage)][same_ahead ? 1 : 0];
        last.valid = true;
        last.hash = params.hash;
        last.program = program;
        last.modules = program->modules.size();
        last.perm = perm;
        last.table = program_table_gen.load(std::memory_order_relaxed);
        last.runtime_info = runtime_info;
    };
    NoteSearch(hw_stage, SearchCalls); // DIAG-SGT-024
    if (regs_override) NoteSearch(hw_stage, SearchAhead);
    // PERF-SGT-026: the program cache is looked up once here (it was twice, and the listings
    // erased from on every stage of every draw). PERF-SGT-468: and a known program is not
    // looked up again below.
    const auto known_program = program_cache.find(params.hash);
    const bool program_known = known_program != program_cache.end();
    if (program_known && !pending_listings.empty()) pending_listings.erase(params.hash);
    if (store_readers && !program_known) {
        auto pending = pending_listings.find(params.hash);
        if (pending == pending_listings.end() && pending_listings.size() < 1024) {
            try { pending = pending_listings.emplace(params.hash, store_readers->List(params.hash).share()).first; }
            catch (const std::bad_alloc&) { /* Use the synchronous listing path. */ }
        }
        if (pending != pending_listings.end()) {
            const bool skip = SkipTranslationWait(sw_stage, params);
            const bool may_skip = regs_override != nullptr || defer_misses || skip;
            if (may_skip && pending->second.wait_for(std::chrono::seconds{0}) != std::future_status::ready) {
                if (t_promote_skipped && !regs_override) { // FIX-SGT-048
                    store_readers->Prioritize(params.hash);
                    t_promote_stop = "the listing of its stored translations";
                    t_promote_hash = params.hash;
                }
                if (!regs_override) { deferred_miss = true; translation_skipped |= skip; }
                else if (RetryBlockedReadAhead()) read_ahead_blocked = true;
                return std::make_tuple(nullptr, vk::ShaderModule{}, u64{0});
            }
            if (!may_skip) {
                if (t_required_lookup_lock && UnlockedShadersEnabled() &&
                    CanUnlockRequired(regs_override != nullptr, force_legacy, fallback_nested,
                                      defer_misses) && PreservesDepthOutput() &&
                    pending->second.wait_for(std::chrono::seconds{0}) != std::future_status::ready) {
                    // The map entry can be erased or rehashed while unlocked. Own its
                    // shared state, then let the outer lookup restart every stage/key.
                    unlocked_listings.push_back(pending->second);
                    deferred_miss = true;
                    return std::make_tuple(nullptr, vk::ShaderModule{}, u64{0});
                }
                pending->second.wait();
            }
        }
    }
    auto [it_pgm, new_program] = program_known ? std::pair{known_program, false}
                                               : program_cache.try_emplace(params.hash);
    if (new_program) {
        it_pgm.value() = std::make_unique<Program>();
        if (use_stored_shaders) {
            const auto pending = pending_listings.find(params.hash);
            if (pending == pending_listings.end()) ListStoredPermutations(params.hash, *it_pgm.value());
            else {
                try { ApplyStoredListing(StoredListing{pending->second.get()}, *it_pgm.value()); }
                catch (...) { ListStoredPermutations(params.hash, *it_pgm.value()); }
                pending_listings.erase(pending);
            }
        }
    }
    // FIX-018: stored permutations of a program with an else after an empty if were translated
    // with the else running for every invocation. Translate those programs again, once; the new
    // permutations start after the stored ones, so their pipelines are new as well.
    static const bool reuse_fix_checks = [] {
        const char* setting = std::getenv("SHADGT_REUSE_SHADER_FIX_CHECKS"); // PERF-SGT-227
        return !(setting && std::string_view(setting) == "0");
    }();
    const bool first_use = [&] {
        if (reuse_fix_checks && it_pgm.value()->use_checked) return false;
        const bool first = else_scope_checked.insert(params.hash).second;
        if (reuse_fix_checks) it_pgm.value()->use_checked = true;
        return first;
    }();
#ifndef NDEBUG
    if (first_use && IsWatchedShader(params.hash)) {
        // DIAG-031: the guest code of watched shaders, raw and as a listing, in the log folder.
        const auto dir = Common::FS::GetUserPath(Common::FS::PathType::LogDir);
        const auto name = fmt::format("gcn_{:#x}", params.hash);
        Common::FS::IOFile{dir / (name + ".bin"), Common::FS::FileAccessMode::Create}.WriteSpan(
            params.code);
        std::ofstream{dir / (name + ".txt")} << Shader::ListGcnCode(params.code);
        LOG_WARNING(Render_Vulkan, "DIAG-031: wrote the code of {}_{:#x} ({} dwords) to {}",
                    hw_stage, params.hash, params.code.size(), (dir / (name + ".txt")).string());
    }
#endif
    // FIX-018/FIX-020: stored translations made before a translator fix that changes them.
    u32 needed_fixes = 0;
    bool legacy_lane_sensitive = false;
    // One program can be used with different compute workgroup sizes. Re-evaluate the cheap
    // policy from its cached code classification for each compute lookup, so an initial
    // <=32-thread use cannot hide a later 64-thread translation needing the fix.
    if (first_use || force_legacy || hw_stage == HwStage::Compute) {
      const auto stored_end = stored_perm_end.find(params.hash);
      const size_t stored_boundary = stored_end == stored_perm_end.end() ? 0 : stored_end->second;
      if (const auto* scan = shader_fix_scans.GetIfNeeded(
            params.hash, first_use, force_legacy, hw_stage == HwStage::Compute, stored_boundary, [&] {
            u32 flags = Shader::HasEmptyScopeBeforeElse(params.code) ? 1u : 0u;
            if (Shader::HasSdwaCompareDestination(params.code)) flags |= 32u;
            if (Shader::HasLegacyMad(params.code)) flags |= 16u;
            return flags;
        }, [&] {
            return std::pair{Shader::HasLaneReads(params.code),
                             Shader::HasLaneReadsAndLoop(params.code)};
        })) {
        needed_fixes |= scan->base_fixes;
        const auto& wg = runtime_info.hw.cs.workgroup_size;
        if (hw_stage == HwStage::Compute && profile.subgroup_size < 64 &&
            wg[0] * wg[1] * wg[2] > 32 && Common::PerfFeatureEnabled(31) &&
            scan->lane_reads_in_loop) {
            needed_fixes |= 8u | 128u; // Wave64 lowering also changes stored loop translations.
        }
        if (hw_stage == HwStage::Compute && profile.subgroup_size < 64 &&
            wg[0] * wg[1] * wg[2] == 64 && Common::PerfFeatureEnabled(31)) {
            needed_fixes |= 128u;
        }
        // FIX-GT7-028 has its own policy and does not depend on the loop-optimization switch.
        // Bit 1024 was also written with unbranching disabled; do not trust it as proof.
        if (hw_stage == HwStage::Compute && profile.subgroup_size < 64 &&
            u64(wg[0]) * wg[1] * wg[2] == 64 &&
            (force_legacy || Shader::LaneReadUnbranchEnabled()) && scan->lane_reads) {
            legacy_lane_sensitive = force_legacy;
            needed_fixes |= Shader::LaneReadFixMarker(true, profile.subgroup_size, 64,
                                                      Shader::LaneReadUnbranchEnabled());
        }
      }
        // NEO-GT7-007: PS4 Pro programs with SDWA compares or selections, stored before they
        // were translated (only Pro code has SDWA, so the base mode never looks). Stores are
        // never cleared for another build here (FIX-271), so the check stays on. Bit 4096: 2048
        // is the lane-read marker of this tree (lane_read_policy.h).
        // At a program's first use only: this block also runs at every compute lookup, and
        // the census decodes the whole program. Both games' Pro mode (NEO-GTS-505).
        static const bool neo = Libraries::Kernel::sceKernelIsNeoMode() != 0; // NEO-GTS-505
        if (neo && first_use) {
            const auto use = Shader::NeoCodeCensus(params.code);
            if (use.sdwa_compares_to_sgpr + use.sdwa_selects != 0) {
                needed_fixes |= 4096u;
            }
        }
    }
    // NEO-GT7-008 (diagnosis, SHADGT_NEO_CENSUS=1): the PS4 Pro encodings each program uses, at
    // its first use; DPP and the MIMG G16/A16/D16 bits are not translated yet.
    static const bool neo_census = [] {
        const char* env = std::getenv("SHADGT_NEO_CENSUS");
        return Libraries::Kernel::sceKernelIsNeoMode() != 0 && env && env[0] == '1';
    }();
    if (neo_census && first_use) {
        const auto use = Shader::NeoCodeCensus(params.code);
        if (use.sdwa_compares_to_sgpr + use.sdwa_selects + use.dpp + use.mimg_g16 + use.mimg_a16 +
                use.mimg_d16 !=
            0) {
            LOG_WARNING(Render_Vulkan,
                        "NEO-GT7-008: {}_{:#x} uses SDWA compares to SGPRs {}, SDWA selections {}, "
                        "DPP {}, MIMG G16 {} A16 {} D16 {}",
                        hw_stage, params.hash, use.sdwa_compares_to_sgpr, use.sdwa_selects,
                        use.dpp, use.mimg_g16, use.mimg_a16, use.mimg_d16);
        }
    }
    const u32 applied_fixes = [&] {
        if (reuse_fix_checks && needed_fixes == 0) return 0u;
        const auto known = else_scope_fixed.find(params.hash);
        const auto session = session_fix_marks.find(params.hash);
        return (known != else_scope_fixed.end() ? known->second.fixes : 0u) |
               (session != session_fix_marks.end() ? session->second : 0u);
    }();
    if ((needed_fixes & ~applied_fixes) != 0) {
        auto& boundary = stored_perm_end[params.hash];
        boundary = std::max(boundary, it_pgm.value()->modules.size());
        if (boundary != 0) {
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-356: diagnostics builds only
            LOG_WARNING(Render_Vulkan,
                        "FIX-018/020: translating {}_{:#x} again (fixes {:#x}, {} stored "
                        "permutations)",
                        hw_stage, params.hash, needed_fixes, boundary);
#endif
            if (!it_pgm.value()->modules.empty()) {
                // Pipelines already built keep the old modules alive.
                program_table_gen.fetch_add(1, std::memory_order_relaxed); // FEAT-SGT-079 (free57)
                retired_programs.push_back(std::move(it_pgm.value()));
                selection_epoch.fetch_add(1, std::memory_order_release); // FEAT-SGT-080
                it_pgm.value() = std::make_unique<Program>();
            }
        }
        if (boundary != 0) {
            else_scope_fixed[params.hash] = {boundary, applied_fixes | needed_fixes};
            SaveElseScopeFixed();
        } else {
            // No stored permutation was observed. Record this only for the current session:
            // another insertion path may have bypassed listing existing disk records.
            session_fix_marks[params.hash] = applied_fixes | needed_fixes;
        }
    }

    // D10's separate store has no trusted record of the current translator fixes. Reuse it only
    // when the guest code does not require one; preserve every legacy file for other uses. Keep
    // this after the normal-store marker update even when this is the program's first use.
    if (force_legacy && (needed_fixes != 0 || legacy_lane_sensitive)) {
        S().legacy_failed = true;
        return std::make_tuple(nullptr, vk::ShaderModule{}, u64{0});
    }
    auto& program = it_pgm.value();
    // FIX-078: translations made on the workers become permutations; a draw (not a read-ahead)
    // first waits for any still running, as one of them is likely the permutation it needs.
    // D10: with the fallback a draw does not wait for translations in progress (the old
    // translations draw meanwhile); only when there are none (fallback_nested).
    // PERF-SGT-468: whether the wait may be skipped is only read when this program has
    // translations in progress or the search below finds nothing, so it is asked then, not on
    // every lookup. Hull stages still ask here: their budget window counts each ask.
    const bool has_jobs = !translate_jobs.empty() && translate_jobs.contains(params.hash);
    bool skip_asked = has_jobs || sw_stage == SwStage::TessellationControl;
    bool skip_wait = skip_asked && SkipTranslationWait(sw_stage, params); // SHD-005
    // PERF-GT7-115: a hull shader's wait is bounded by the window's budget; past it the draw is
    // skipped like a SHD-005 one.
    const bool hs_budgeted = has_jobs && HullWaitBudgeted(sw_stage, params);
    if (has_jobs && !HarvestTranslations(params.hash, regs_override == nullptr && !force_legacy && !skip_wait &&
                                              (!legacy_fallback || fallback_nested),
                             hw_stage, sw_stage, runtime_info, binding, hs_budgeted)) {
        skip_wait = true;
        ++HsWindow().skipped;
    }
    // D10: a key is made of new translations only, or (forced) of old ones only.
    if (force_legacy) {
        if (auto legacy = TryLegacyProgram(hw_stage, params, runtime_info, binding)) {
            S().key_uses_legacy = true;
            return *legacy;
        }
        S().legacy_failed = true;
        return std::make_tuple(nullptr, vk::ShaderModule{}, u64{0});
    }
    std::optional<Common::PhaseTimer> match_timer{std::in_place, Common::Phase::ProgramMatch};
    // Diagnostic for runaway permutations: why each existing permutation was rejected.
    std::string mismatch_reasons;
    // FEAT-GTS-470 phase 1 (SHADGT_DIAG_SPEC_MISS=1): why stored permutations (from this GPU's
    // play or from another GPU's manifest) were rejected, counted when a new one is made.
    static const bool diag_spec_miss = [] {
        const char* env = std::getenv("SHADGT_DIAG_SPEC_MISS");
        return env && env[0] == '1';
    }();
    std::vector<const char*> spec_miss_reasons;
    // Why a permutation was not compared at all (no reason recorded for it).
    u32 diag_with_info = 0, diag_skipped_flags = 0, diag_no_spec = 0, diag_memo = 0;
    // PERF-044: replay the last search when its inputs are the same. -DisablePerf 56.
    static const bool memo_enabled = Common::PerfFeatureEnabled(56);
    static const bool own_ahead_match = [] {
        const char* value = std::getenv("SHADGT_READ_AHEAD_OWN_MATCH");
        return !(value && value[0] == '0');
    }();
    const bool ahead = own_ahead_match && regs_override != nullptr;
    auto& memo = program->SearchMemo(ahead);
    auto& last_match = program->SearchLastMatch(ahead);
    const bool memo_stage = memo_enabled && (hw_stage == HwStage::Fragment ||
                                             hw_stage == HwStage::Compute);
    bool memo_usable = memo_stage && memo.valid &&
                       memo.modules_size == program->modules.size() &&
                       std::ranges::equal(memo.user_data, params.user_data) && // cheapest first
                       memo.start == binding && memo.runtime_info == runtime_info;
    if (memo_usable) NoteSearch(hw_stage, SearchMemo); // DIAG-SGT-024
    const auto start_binding = binding;
    boost::container::small_vector<std::vector<u32>, 4> flats;
    // Leaves the memo's replay: the buffers of the permutations before `end` were the memo's.
    const auto stop_replay = [&](size_t end) {
        memo_usable = false;
        flats.clear();
        for (size_t i = 0; i < end; ++i) {
            flats.push_back(i < memo.flats.size() ? memo.flats[i] : std::vector<u32>{});
        }
    };
    // R7: the permutation the last search found is tried first; a program has up to dozens and
    // each one tried builds a specialization (the command thread's largest cost per draw).
    // -DisablePerf 133 searches from the first every time.
    static const bool last_first = Common::PerfFeatureEnabled(133);
    if (last_first && !memo_usable && hw_stage != HwStage::Hull && !same_r7_failed && // free57: tested above
        last_match < program->modules.size()) {
        auto& permutation = program->modules[last_match];
        if (permutation.info && !permutation.stored) {
            auto& info = *permutation.info;
            const bool matched =
                LastMatchHolds(hw_stage, permutation, params, runtime_info, profile, binding);
            if (matched &&
                !(regs_override && !ReadAheadNewShadersEnabled() &&
                  !info.attribute_flags_known && IsTessEmulatedDraw()) &&
                !(AsyncTranslation() && !info.attribute_flags_known && IsTessEmulatedDraw())) {
                if (!info.attribute_flags_known && IsTessEmulatedDraw()) {
                    RecoverAttributeFlags(info, permutation.spec, params, runtime_info,
                                          last_match);
                }
                info.AddBindings(binding);
                if (auto& fetch = permutation.spec.fetch_shader_data; !fetch.Empty()) {
                    S().fetch_shader = &fetch;
                }
                note_same(program.get(), last_match); // FEAT-SGT-079 (free57)
                return std::make_tuple(&info, permutation.module,
                                       HashCombine(params.hash, last_match));
            }
        }
    }
    bool tess_checked = false;
    NoteSearch(hw_stage, SearchLoop); // DIAG-SGT-024
    for (size_t perm_idx = 0; perm_idx < program->modules.size(); ++perm_idx) {
        auto& permutation = program->modules[perm_idx];
        if (!permutation.info) {
            if (memo_stage && !memo_usable) {
                flats.emplace_back();
            }
            continue;
        }
        auto& info = *permutation.info;
        ++diag_with_info;
        info.pgm_base = params.Base();
        info.user_data = params.user_data;
        {
            Common::PhaseTimer flat_timer{Common::Phase::SelFlatten};
            const Native::LockTime::SelScope sel_part{Native::LockTime::SelWalk}; // FEAT-SGT-079 (free56)
            info.RefreshFlatBuf();
        }
        if (hw_stage == HwStage::Hull && !tess_checked) {
            // FIX-058: checked with the first translation's info, before a new permutation
            // could be made from garbage constants.
            tess_checked = true;
            if (!SaneTessConstants(info, liverpool, regs_override != nullptr)) {
                return std::make_tuple(nullptr, vk::ShaderModule{}, u64{0});
            }
        }
        if (memo_usable && (perm_idx > memo.perm || memo.flats[perm_idx] != info.flattened_ud_buf)) {
            // The inputs differ from here on; the search goes on the usual way.
            stop_replay(perm_idx);
        }
        if (memo_stage && !memo_usable) {
            flats.push_back(info.flattened_ud_buf);
        }
        // Old cache metadata needs a fresh translation to recover attribute flags.
        // Let the existing worker miss path do it instead of recompiling here.
        if ((AsyncTranslation() || (regs_override && !ReadAheadNewShadersEnabled())) &&
            !info.attribute_flags_known && IsTessEmulatedDraw()) {
            ++diag_skipped_flags;
            continue;
        }
        bool matches;
        if (memo_usable) {
            matches = perm_idx == memo.perm;
            ++diag_memo;
        } else {
            std::optional<Common::PhaseTimer> spec_timer{std::in_place, Common::Phase::SelSpec};
            std::optional<Native::LockTime::SelScope> sel_part{std::in_place, Native::LockTime::SelCompare}; // free56
            NoteSearch(hw_stage, SearchLoopSpecs); // DIAG-SGT-024
            const auto spec = TryMatchingSpecialization(info, runtime_info, profile, binding);
            sel_part.reset();
            spec_timer.reset();
            if (!spec) {
                ++diag_no_spec;
                continue;
            }
            matches = permutation.spec == *spec;
            if (!matches && diag_spec_miss) {
                u32 index{};
                const char* reason = permutation.spec.FirstDifference(*spec, index);
                reason = reason ? reason : "none";
                if (std::ranges::find(spec_miss_reasons, reason) == spec_miss_reasons.end()) {
                    spec_miss_reasons.push_back(reason);
                }
            }
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-025: a string built per rejected permutation, for a log
            if (!matches && program->modules.size() >= 4 && mismatch_reasons.size() < 600) {
                u32 index{};
                const char* reason = permutation.spec.FirstDifference(*spec, index);
                mismatch_reasons +=
                    fmt::format(" {}:{}[{}]", perm_idx, reason ? reason : "none", index);
            }
#endif
        }
        // Newly active resources must match the compiled specialization; inactive ones can reuse
        // it.
        if (!matches) {
            continue;
        }
        if (permutation.stored) {
            // PERF-032: a stored translation matched; its SPIR-V is read now.
            permutation.stored = false;
            permutation.module = LoadStoredModule(params.hash, perm_idx);
            permutation.reloadable = static_cast<bool>(permutation.module); // FIX-SGT-396
            if (!permutation.module) {
                permutation.info.reset();
                if (memo_usable) {
                    stop_replay(perm_idx + 1);
                }
                memo.valid = false;
                continue;
            }
            // FEAT-GTS-470: binding is still the stage's start here (bindings are added below).
            RecordStoredUse(hw_stage, sw_stage, params, runtime_info, binding, perm_idx);
        }
        if (memo_stage && !memo_usable) {
            memo.valid = true;
            memo.perm = perm_idx;
            memo.modules_size = program->modules.size();
            memo.runtime_info = runtime_info;
            memo.start = start_binding;
            memo.user_data.assign(params.user_data.begin(), params.user_data.end());
            memo.flats.assign(flats.begin(), flats.end());
        }
        last_match = perm_idx; // R7
        if (!memo_usable) NoteSearch(hw_stage, SearchLoopMatched); // DIAG-SGT-024
        if (!memo_usable && SpecFastMode()) RecordSpecInputs(permutation, info, runtime_info, binding);
        if (!info.attribute_flags_known && IsTessEmulatedDraw()) {
            RecoverAttributeFlags(info, permutation.spec, params, runtime_info, perm_idx);
        }
        info.AddBindings(binding);
        if (auto& fetch = permutation.spec.fetch_shader_data; !fetch.Empty()) {
            S().fetch_shader = &fetch;
        }
        note_same(program.get(), perm_idx); // FEAT-SGT-079 (free57)
        return std::make_tuple(&info, permutation.module, HashCombine(params.hash, perm_idx));
    }
    match_timer.reset();
    NoteSearch(hw_stage, SearchNone); // DIAG-SGT-024: no permutation matched
    // A queued state owns registers, but not the guest resources they point to. Reuse
    // known permutations for read-ahead; let the actual draw translate a new one.
    if (regs_override && !ReadAheadNewShadersEnabled()) {
#ifndef NDEBUG
        ++queued_state_stats.new_shader_deferred;
#endif
        return std::make_tuple(nullptr, vk::ShaderModule{}, u64{0});
    }
    if (diag_spec_miss && !regs_override) {
        // FEAT-GTS-470 phase 1: a draw needs a translation no stored permutation gives, counted
        // per stage and reason, once per program and set of reasons (the async path asks again
        // every draw until its translation is ready).
        static std::map<std::string, u64> reasons;
        static std::unordered_set<u64> seen;
        static u64 misses = 0, without_any = 0;
        u64 seen_key = params.hash;
        for (const char* reason : spec_miss_reasons) seen_key = HashCombine(seen_key, XXH3_64bits(reason, std::strlen(reason)));
        if (seen.insert(seen_key).second) {
            ++misses;
            if (spec_miss_reasons.empty()) {
                ++without_any;
                // Which of the four: no permutation with metadata, all skipped for missing
                // attribute flags (tessellated), no buildable specialization, decided by the memo.
                const char* why = diag_with_info == 0 ? "no permutation"
                                  : diag_skipped_flags == diag_with_info ? "attribute flags"
                                  : diag_no_spec != 0 ? "no specialization"
                                  : diag_memo != 0 ? "memo" : "other";
                ++reasons[fmt::format("{}/none: {}", hw_stage, why)];
                static u32 listed = 0;
                if (++listed <= 1000) {
                    LOG_WARNING(Render_Vulkan, "FEAT-GTS-470 nothing to compare: {} {:016x} {} "
                                "(permutations {}, with metadata {})", hw_stage, params.hash, why,
                                program->modules.size(), diag_with_info);
                }
            }
            for (const char* reason : spec_miss_reasons) {
                ++reasons[fmt::format("{}/{}", hw_stage, reason)];
            }
            if (misses <= 20 || misses % 100 == 0) {
                std::string summary;
                for (const auto& [name, count] : reasons) summary += fmt::format(" {}={}", name, count);
                LOG_WARNING(Render_Vulkan, "FEAT-GTS-470: {} new translations, {} with no stored "
                            "permutation to compare; rejected because:{}", misses, without_any, summary);
            }
        }
    }
    if (AsyncTranslation()) {
        // FIX-078: a translation the workers made for these inputs.
        const bool read_ahead = regs_override != nullptr;
        const bool insert = !read_ahead || RetryBlockedReadAhead();
        if (TakeReadyTranslation(hw_stage, sw_stage, params.hash, *program, params, runtime_info,
                                 binding, insert)) {
            if (!insert) {
                return std::make_tuple(nullptr, vk::ShaderModule{}, u64{0});
            }
            return GetProgram(hw_stage, sw_stage, params, binding);
        }
        // D10: the new translation is made on a worker; meanwhile the draw's key is made of the
        // old renderer's translations (GetGraphicsPipeline / GetComputePipeline). Without them,
        // the usual way (fallback_nested).
        if (legacy_fallback && !MenusWait() && !read_ahead && !fallback_nested) {
            if (QueueTranslation(hw_stage, sw_stage, params, runtime_info, binding, true)) {
#ifndef NDEBUG
                ++legacy_stats.queued;
#endif
            }
            fallback_miss = true;
            return std::make_tuple(nullptr, vk::ShaderModule{}, u64{0});
        }
        // FIX-SGT-094: a translation the walker storage refuses now is a plain miss. Nothing is
        // queued for it, so it sets no deferred_miss: with one, the key builder looked each such
        // draw up again up to 8 times, with a read-ahead (094b's race at the wall: 13.5 fps).
        if (!WalkerTranslationAllowed(params.hash, hw_stage)) {
            return std::make_tuple(nullptr, vk::ShaderModule{}, u64{0});
        }
        const bool unlocked = t_required_lookup_lock && UnlockedShadersEnabled() && !read_ahead &&
                              !force_legacy && !fallback_nested && PreservesDepthOutput();
        if (!skip_asked) { // PERF-SGT-468
            skip_wait = SkipTranslationWait(sw_stage, params);
            skip_asked = true;
        }
        if (read_ahead || defer_misses || skip_wait || unlocked) {
            // A shader an upcoming draw needs (or this draw, which looks again once the next
            // draws' shaders are queued too); translated on a worker while this thread reads
            // on. No key without it: the state is skipped for now. SHD-005: a stage's bindings
            // no longer follow from the stages before it, so a race queues every missing stage
            // of the draw at once and skips it.
            // FIX-SGT-048: a promoted draw's translation is queued as a required one (first in
            // the queue, never dropped as too old) and moved to the front; nothing waits for it.
            const bool promote = t_promote_skipped && !read_ahead && !unlocked;
            if (!S().stage_deferred || skip_wait || unlocked || promote ||
                (read_ahead && RetryBlockedReadAhead())) {
                S().stage_deferred = true;
                QueueTranslation(hw_stage, sw_stage, params, runtime_info, binding,
                                 !unlocked && !promote);
            }
            if (unlocked) NoteRequiredTranslations(params.hash, hw_stage, sw_stage, runtime_info, binding);
            if (promote) PromoteTranslations(params.hash, hw_stage, sw_stage, runtime_info, binding);
            if (!read_ahead) {
                deferred_miss = true;
                translation_skipped |= skip_wait;
            } else if (RetryBlockedReadAhead()) {
                read_ahead_blocked = true;
            }
            return std::make_tuple(nullptr, vk::ShaderModule{}, u64{0});
        }
        // A required command (compute, depth bake or other dependency) cannot be
        // dropped, but its translation can still execute on the worker. Retry
        // once if a prior job used different guest resource specializations.
        for (u32 attempt = 0; attempt < 2; ++attempt) {
            QueueTranslation(hw_stage, sw_stage, params, runtime_info, binding);
            HarvestTranslations(params.hash, true, hw_stage, sw_stage, runtime_info, binding);
            if (TakeReadyTranslation(hw_stage, sw_stage, params.hash, *program, params,
                                     runtime_info, binding, true)) {
                return GetProgram(hw_stage, sw_stage, params, binding);
            }
        }
        // Retain the required-draw fallback below if worker snapshot/translation
        // failed. In particular, never silently omit a one-time shadow bake.
    }

    // PERF-013: runtime permutations used to take the next free slot of this session, which
    // depends on which stored permutations were preloaded. A slot already used in the stored
    // cache then got a different specialization, overwriting the stored shader and leaving
    // every pipeline that used it unloadable ("stale"; about 1,085 per GT Sport run, compiled
    // again in every race). Start after the stored indices instead.
    if (!WalkerTranslationAllowed(params.hash, hw_stage)) { // FIX-SGT-094, before the slot's probes
        return std::make_tuple(nullptr, vk::ShaderModule{}, u64{0});
    }
    size_t perm_idx = program->modules.size();
    if (const auto it = stored_perm_end.find(params.hash); it != stored_perm_end.end()) {
        perm_idx = std::max(perm_idx, it->second);
    }
    perm_idx = UnoccupiedShaderSlot(params.hash, perm_idx);
    const u64 perm_hash = HashCombine(params.hash, perm_idx);
    if (!mismatch_reasons.empty()) {
        static u64 runaway_events = 0;
        if (++runaway_events <= 40 || runaway_events % 500 == 0) {
            LOG_WARNING(Render_Vulkan, "New permutation {} of {}_{:#x} (event {}); rejected:{}",
                        perm_idx, hw_stage, params.hash, runaway_events, mismatch_reasons);
        }
    }
    const auto start = binding;
    auto info = std::make_unique<Shader::Info>(hw_stage, sw_stage, params);
    // Compilation passes may adjust their runtime info (clip-distance emulation adds a fragment
    // input). The stored key must use the unmodified runtime info, or it never matches the next
    // lookup and the same module is recompiled for every draw.
    auto compile_runtime_info = runtime_info;
    NewShaderWork new_shader; // FIX-SGT-411: a store miss translated here, on the command thread
    new_shader.Take();
    const auto module = CompileModule(*info, compile_runtime_info, params.code, perm_idx, binding);
    new_shader.Release();
    info->new_this_session = true;
    if (!module) {
        // A failed allocation/translation must not install a permanently unmatched null module.
        binding = start;
        return std::make_tuple(nullptr, vk::ShaderModule{}, u64{0});
    }
    NoteWalkerTranslated(params.hash, hw_stage); // FIX-SGT-094
    auto spec = Shader::StageSpecialization(*info, runtime_info, profile, start);
    KeepCompiledTessellationLayout(spec, compile_runtime_info);
    RegisterShaderMeta(*info, spec.fetch_shader_data, spec, perm_hash, perm_idx);
    const auto* info_ptr = info.get();
    program->InsertPermut(module, std::move(spec), std::move(info), perm_idx);
    program->modules[perm_idx].spv_hash = last_spv_hash;
    LogRepeatedPermutation(*program, perm_idx, hw_stage, params.hash);
    if (auto& fetch = program->modules[perm_idx].spec.fetch_shader_data; !fetch.Empty()) {
        S().fetch_shader = &fetch;
    }
    return std::make_tuple(info_ptr, module, perm_hash);
}

void PipelineCache::LogRepeatedPermutation(const Program& program, size_t perm_idx,
                                           Shader::HwStage hw_stage, u64 pgm_hash) {
    // FIX-043 diagnostic: a new permutation whose SPIR-V equals an existing one's was translated
    // only because their keys differ in a property its code does not read.
    const auto& added = program.modules[perm_idx];
    if (added.spv_hash == 0) {
        return;
    }
    for (size_t i = 0; i < program.modules.size(); ++i) {
        const auto& other = program.modules[i];
        if (i == perm_idx || !other.info || other.spv_hash != added.spv_hash) {
            continue;
        }
        static u64 repeats = 0;
        ++repeats;
        if (repeats <= 40 || repeats % 200 == 0) {
            u32 index{};
            const char* reason = other.spec.FirstDifference(added.spec, index);
            LOG_WARNING(Render_Vulkan,
                        "FIX-043: permutation {} of {}_{:#x} has the same SPIR-V as permutation "
                        "{} (keys differ first in {}[{}]); {} such repeats so far",
                        perm_idx, hw_stage, pgm_hash, i, reason ? reason : "none", index, repeats);
        }
        return;
    }
}

bool PipelineCache::IsTessEmulatedDraw() const {
    const auto prim = Regs().primitive_type;
    return prim == AmdGpu::PrimitiveType::RectList ||
           (prim == AmdGpu::PrimitiveType::QuadList && !QuadListAsTriangles());
}

bool PipelineCache::QuadListAsTriangles() const {
    // PERF-028: the rasterizer draws quad lists as triangle lists through generated indices
    // (Rasterizer::BindQuadListIndices). Their pipeline is a plain triangle-list pipeline, and
    // the vertex shader writes the fragment shader's inputs directly.
    return Regs().primitive_type == AmdGpu::PrimitiveType::QuadList &&
           !S().draw_indirect_params.tessellate_quads && Common::PerfFeatureEnabled(28);
}

void PipelineCache::RecoverAttributeFlags(Shader::Info& info,
                                          const Shader::StageSpecialization& spec,
                                          const Shader::ShaderParams& params,
                                          const Shader::RuntimeInfo& runtime_info,
                                          size_t perm_idx) {
#ifndef NDEBUG
    Shader::SrtArenaTrace::OriginScope arena_origin{Shader::SrtArenaTrace::Origin::Flags};
#endif
    // FIX-012: a shader from a cache entry stored without its attribute loads/stores is
    // translated again for them (its stored SPIR-V is kept), because the rect/quad-list helper
    // shaders forward exactly the outputs these flags name. The entry is stored again with them.
    Common::GuestClock::CompilePause hold{Common::GuestClock::HoldSite::Retranslate}; // FIX-044
    Shader::Info translated{info.hw_stage, info.sw_stage, params};
    auto translate_runtime_info = runtime_info;
    [[maybe_unused]] const auto program =
        Shader::TranslateProgram(params.code, pools, translated, translate_runtime_info, profile);
    info.loads = translated.loads;
    info.stores = translated.stores;
    info.attribute_flags_known = true;
    RegisterShaderMeta(info, spec.fetch_shader_data, spec, HashCombine(params.hash, perm_idx),
                       perm_idx);
}

std::optional<vk::ShaderModule> PipelineCache::ReplaceShader(vk::ShaderModule module,
                                                             std::span<const u32> spv_code) {
    std::unique_lock lock{lookup_mutex};
    if (!CanReplaceShader(unlocked_required_waits,
                          !pending_builds.empty() || (build_workers && build_workers->Busy()))) {
        LOG_WARNING(Render_Vulkan, "Shader replacement deferred while pipeline builds are active");
        return std::nullopt;
    }
    std::optional<vk::ShaderModule> new_module{};
    for (const auto& [_, program] : program_cache) {
        for (auto& m : program->modules) {
            if (m.module == module) {
                const auto& d = instance.GetDevice();
                ForgetModuleCode(d, m.module);
                d.destroyShaderModule(m.module);
                m.module = CompileSPV(spv_code, d, instance.IsShaderObjectEnabled());
                new_module = m.module;
            }
        }
    }
    if (module_related_pipelines.contains(module)) {
        auto& pipeline_keys = module_related_pipelines[module];
        for (auto& key : pipeline_keys) {
            if (std::holds_alternative<GraphicsPipelineKey>(key)) {
                auto& graphics_key = std::get<GraphicsPipelineKey>(key);
                graphics_pipelines.erase(graphics_key);
                selection_epoch.fetch_add(1, std::memory_order_release); // FEAT-SGT-080
                ++graphics_epoch; // FEAT-SGT-079 (free44)
                prewarm_unclaimed.erase(graphics_key); // FIX-GTS-468
            } else if (std::holds_alternative<ComputePipelineKey>(key)) {
                auto& compute_key = std::get<ComputePipelineKey>(key);
                compute_pipelines.erase(compute_key);
                pending_computes.erase(compute_key); // PERF-GTS-493
            }
        }
    }
    return new_module;
}

std::string PipelineCache::GetShaderName(Shader::HwStage stage, u64 hash,
                                         std::optional<size_t> perm) {
    if (perm) {
        return fmt::format("{}_{:#018x}_{}", stage, hash, *perm);
    }
    return fmt::format("{}_{:#018x}", stage, hash);
}

void PipelineCache::DumpShader(std::span<const u32> code, u64 hash, Shader::HwStage stage,
                               size_t perm_idx, std::string_view ext) {
#ifndef NDEBUG
    if (!EmulatorSettings.IsDumpShaders()) {
        return;
    }

    using namespace Common::FS;
    const auto dump_dir = GetUserPath(PathType::ShaderDir) / "dumps";
    if (!std::filesystem::exists(dump_dir)) {
        std::filesystem::create_directories(dump_dir);
    }
    const auto filename = fmt::format("{}.{}", GetShaderName(stage, hash, perm_idx), ext);
    const auto file = IOFile{dump_dir / filename, FileAccessMode::Create};
    file.WriteSpan(code);
#else
    (void)code; (void)hash; (void)stage; (void)perm_idx; (void)ext;
#endif
}

std::optional<std::vector<u32>> PipelineCache::GetShaderPatch(u64 hash, Shader::HwStage stage,
                                                              size_t perm_idx,
                                                              std::string_view ext) {

    using namespace Common::FS;
    const auto patch_dir = GetUserPath(PathType::ShaderDir) / "patch";
    if (!std::filesystem::exists(patch_dir)) {
        std::filesystem::create_directories(patch_dir);
    }
    const auto filename = fmt::format("{}.{}", GetShaderName(stage, hash, perm_idx), ext);
    const auto filepath = patch_dir / filename;
    if (!std::filesystem::exists(filepath)) {
        return {};
    }
    const auto file = IOFile{patch_dir / filename, FileAccessMode::Read};
    std::vector<u32> code(file.GetSize() / sizeof(u32));
    file.Read(code);
    return code;
}
} // namespace Vulkan


namespace Vulkan {

} // namespace Vulkan
