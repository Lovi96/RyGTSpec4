// REFACTOR-SGT-308: PipelineCache's compiled modules, stored listings and pipeline recipes, moved from vk_pipeline_cache.cpp.
#include "video_core/renderer_vulkan/vk_pipeline_cache_internal.h"
#include "video_core/shader_store_codec.h"
#include "video_core/shader_store_policy.h"

#include <span>
#include <sstream>

namespace Vulkan {


vk::ShaderModule PipelineCache::CompileModule(Shader::Info& info, Shader::RuntimeInfo& runtime_info,
                                              const std::span<const u32>& code, size_t perm_idx,
                                              Shader::Backend::Bindings& binding) {
#ifndef NDEBUG
    Shader::SrtArenaTrace::OriginScope arena_origin{Shader::SrtArenaTrace::Origin::Synchronous};
#endif
    // FIX-044: translating a shader on the GPU thread holds the guest clocks; a PS4 runs
    // precompiled shaders, so the game never sees this time pass.
    Common::GuestClock::CompilePause hold{Common::GuestClock::HoldSite::CompileModule};
    ++Common::GetWorkCounters().shaders_compiled;
    RYDIAG_SCOPE(ShaderCompile, info.pgm_hash);
    last_spv_hash = 0;
    LOG_INFO(Render_Vulkan, "Compiling {} shader {:#x} {}", info.hw_stage, info.pgm_hash,
             perm_idx != 0 ? "(permutation)" : "");
    DumpShader(code, info.pgm_hash, info.hw_stage, perm_idx, "bin");

    Shader::Optimization::g_diag_compiling_code = code;
    Shader::Optimization::g_diag_compiling_hash = info.pgm_hash;
#ifndef NDEBUG
    const auto translate_start = std::chrono::steady_clock::now();
#endif
    std::vector<u32> spv;
    try {
        // FIX-034: a shader the translator cannot handle no longer stops the emulator. Its
        // draws are skipped and it is reported once, so one run lists every such shader.
        Common::RecoverableScope recoverable;
        const auto ir_program = Shader::TranslateProgram(code, pools, info, runtime_info, profile);
        spv = Shader::Backend::SPIRV::EmitSPIRV(profile, runtime_info, ir_program, binding);
    } catch (const Shader::SrtStorageFull& full) {
        // FIX-SGT-094: GetProgramImpl translates it again only once its walker could fit.
        LOG_ERROR(Render_Vulkan,
                  "SHADER-FAIL: {} shader {:#x} (permutation {}, {} dwords) could not be "
                  "translated: {}; draws that use it are skipped",
                  info.hw_stage, info.pgm_hash, perm_idx, code.size(), full.what());
        NoteWalkerRefused(info.pgm_hash, info.hw_stage, full.bytes);
        return {};
    } catch (const Common::RecoverableFailure& e) {
        LOG_ERROR(Render_Vulkan,
                  "SHADER-FAIL: {} shader {:#x} (permutation {}, {} dwords) could not be "
                  "translated: {}; draws that use it are skipped",
                  info.hw_stage, info.pgm_hash, perm_idx, code.size(), e.what());
        DumpFailedShader(code, info.pgm_hash, info.hw_stage);
        return {};
    } catch (const std::bad_alloc&) {
        ReportShaderAllocationFailure(info.hw_stage, info.pgm_hash, info.pgm_base, code.size(),
                                      "synchronous translation");
        return {};
    }
#ifndef NDEBUG
    const auto translate_end = std::chrono::steady_clock::now();
#endif
    DumpShader(spv, info.pgm_hash, info.hw_stage, perm_idx, "spv");
    last_spv_hash = XXH3_64bits(spv.data(), spv.size() * sizeof(u32));
    if (!Common::PerfFeatureEnabled(44)) {
        // FIX-043 off (-DisablePerf 44): permutations keyed on every resource property.
        info.resource_usage_known = false;
    }

    vk::ShaderModule module;

    auto patch = GetShaderPatch(info.pgm_hash, info.hw_stage, perm_idx, "spv");
    const bool is_patched = patch && EmulatorSettings.IsPatchShaders();
    if (is_patched) {
        LOG_INFO(Loader, "Loaded patch for {} shader {:#x}", info.hw_stage, info.pgm_hash);
        module = CompileSPV(*patch, instance.GetDevice(), instance.IsShaderObjectEnabled());
    } else {
        module = CompileSPV(spv, instance.GetDevice(), instance.IsShaderObjectEnabled());
    }
#ifndef NDEBUG
    // PERF-DIAG-013: where runtime shader compile time goes.
    LOG_WARNING(
        Render_Vulkan, "Shader {} {:#x}: translate {:.1f} ms, module {:.1f} ms, {} words",
        info.hw_stage, info.pgm_hash,
        std::chrono::duration<double, std::milli>(translate_end - translate_start).count(),
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - translate_end)
            .count(),
        spv.size());
#endif

    const auto name = GetShaderName(info.hw_stage, info.pgm_hash, perm_idx);
    Vulkan::SetObjectName(instance.GetDevice(), module, name);
    if (EmulatorSettings.IsShaderCollect()) {
        DebugState.CollectShader(name, info.sw_stage, module, spv, code,
                                 patch ? *patch : std::span<const u32>{}, is_patched);
    }
    // The cache writer now takes ownership instead of copying. Finish optional
    // shader collection before handing the SPIR-V allocation to that worker.
    RegisterShaderBinary(std::move(spv), info.pgm_hash, perm_idx);
    return module;
}

PipelineCache::StoredListing PipelineCache::ReadStoredListing(u64 pgm_hash) {
    return ReadStoredListing(pgm_hash, Storage::DataBase::Instance());
}

PipelineCache::StoredListing PipelineCache::ReadStoredListing(u64 pgm_hash,
                                                              Storage::DataBase& store) {
    // Each permutation is stored as <perm hash>.meta (key and shader info) and
    // <program hash>_<index>.spv; indices are dense from 0 (PERF-013 numbers runtime ones after
    // the stored ones), so the listing stops after a run of missing indices. Only file reads, so
    // the PERF-038 reader thread can do it too.
    StoredListing listing{.pgm_hash = pgm_hash};
    // DIAG-191 (diagnosis, SHADGT_RETRANSLATE=<hex hash>,...): these programs are translated
    // again (and dumped with GPU.dump_shaders) instead of loaded from the store.
    static const std::vector<u64> retranslate = [] {
        std::vector<u64> hashes;
        if (const char* env = std::getenv("SHADGT_RETRANSLATE"); env && *env) {
            const std::string list{env};
            for (size_t start = 0; start < list.size();) {
                const size_t end = std::min(list.find(',', start), list.size());
                hashes.push_back(std::stoull(list.substr(start, end - start), nullptr, 16));
                start = end + 1;
            }
        }
        return hashes;
    }();
    // FIX-GT7-460: the store's copy may be from before the limit; it is small and translated once a session.
    if (std::ranges::find(retranslate, pgm_hash) != retranslate.end() || ((pgm_hash == 0x542d1c1c || pgm_hash == 0x850c97f9) && Common::IsGt7())) {
        return listing;
    }
    u32 missing = 0;
    for (size_t perm_idx = 0; perm_idx < 512 && missing < 8; ++perm_idx) {
        const auto name = fmt::format("{:#018x}", HashCombine(pgm_hash, perm_idx));
        if (!store.Exists(Storage::BlobType::ShaderMeta, name)) {
            ++missing;
            continue;
        }
        missing = 0;
        auto& entry = listing.entries.emplace_back();
        entry.perm_idx = perm_idx;
        store.Load(Storage::BlobType::ShaderMeta, name, entry.meta);
        entry.has_spv = store.Exists(Storage::BlobType::ShaderBinary,
                                     fmt::format("{:#018x}_{}", pgm_hash, perm_idx));
    }
    return listing;
}

// PERF-GTS-479: a stored translation whose buffer has no direct path (SSBO only) is refused when
// the learned file no longer says that buffer is never read in place (a read in place was seen
// since, or learning is off or not loaded): that buffer gets its direct path back. Without D2 the
// flag changes nothing.
// PERF-GTS-490: a stored translation WITH the direct path is kept even when the learned file says
// the buffer is never read in place. Binding follows the translation's own flags, and the direct
// path reads both ways (the run that stored it played with it); dropping it only saved compile time
// already paid, and the new SPIR-V then missed the driver cache. A second cold GT7 start had
// translated 2,201 shaders and built ~2,000 pipelines again (median 334 ms, freezes up to 2.4 s);
// with this, 34 programs of the first start and median builds of 1 ms (RTX 4070 only). New
// translations still follow the learned path. SHADGT_KEEP_DIRECT_TRANSLATIONS=0: PERF-GTS-479's
// strict rule (any difference refused).
static bool LearnedDirectMatches(const Shader::Info& info, const Shader::Profile& profile) {
    if (!profile.direct_buffers) {
        return true;
    }
    const bool keep_direct = KeepDirectTranslations();
    for (u32 i = 0; i < info.buffers.size(); ++i) {
        const auto& buffer = info.buffers[i];
        if (!buffer.IsDirectCandidate()) {
            continue;
        }
        const bool learned_off = Shader::DirectLearning::NoDirect(
            info.pgm_hash, i,
            Shader::DirectLearning::StageInPlace(info.hw_stage, info.sw_stage)); // PERF-SGT-257/262
        if (buffer.NoDirect() ? !learned_off : (learned_off && !keep_direct)) {
            return false;
        }
    }
    return true;
}

void PipelineCache::ApplyStoredListing(StoredListing&& listing, Program& program) {
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-356: PERF-032's report and its counts, diagnostics builds only
    static u64 programs = 0;
    static u64 listed = 0;
    static u64 stale = 0;
#endif
    const u64 pgm_hash = listing.pgm_hash;
    for (auto& entry : listing.entries) {
        const size_t perm_idx = entry.perm_idx;
        // A metadata slot belongs to the store even if this renderer cannot
        // read its version or profile. Never overwrite the other engine's data.
        auto& occupied_end = stored_perm_end[pgm_hash];
        occupied_end = NextUnusedStoredSlot(occupied_end, perm_idx);
        auto info = std::make_unique<Shader::Info>();
        Shader::StageSpecialization spec{};
        spec.info = info.get();
        size_t stored_idx{};
        Serialization::Archive ar{std::move(entry.meta)};
        // Entries of another format version, cut short, or for another program are skipped.
        bool valid = false;
        try {
            Common::RecoverableScope recoverable;
            valid = ar.SizeBytes() >= 24 && LoadShaderMeta(ar, *info, spec, stored_idx);
        } catch (const Shader::SrtStorageFull&) {
            // FIX-SGT-094: not of another version: the walker storage was full. Counted apart;
            // the permutation is lost for the session, and translated again (through the memo)
            // if its draws come and the storage has room.
            ++walker_refused_entries;
            continue;
        } catch (const Common::RecoverableFailure&) {
            valid = false;
        }
        if (!valid || stored_idx != perm_idx || info->pgm_hash != pgm_hash) {
#ifdef SHADGT_DIAGNOSTICS
            ++stale;
#endif
            continue;
        }
        // D10: stored before D2, the byte uses_direct takes was padding.
        info->uses_direct = std::ranges::any_of(info->buffers, [](const auto& buffer) {
            return buffer.buffer_type == Shader::BufferType::DirectTable;
        });
        auto& end = stored_perm_end[pgm_hash];
        end = std::max(end, perm_idx + 1);
        // FIX-018/020: translated before a translator fix this program needs.
        if (const auto fixed = else_scope_fixed.find(pgm_hash);
            fixed != else_scope_fixed.end() && perm_idx < fixed->second.boundary) {
            continue;
        }
        // PERF-GTS-479/490: translated without a direct path the learned file now wants back.
        if (!LearnedDirectMatches(*info, profile)) {
            continue;
        }
        if (!entry.has_spv) {
            continue;
        }
        if (perm_idx < program.modules.size() && program.modules[perm_idx].info) {
            continue;
        }
        program.InsertPermut({}, std::move(spec), std::move(info), perm_idx);
        program.modules[perm_idx].stored = true;
#ifdef SHADGT_DIAGNOSTICS
        ++listed;
#endif
    }
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-356: diagnostics builds only
    if (++programs % 500 == 0) {
        LOG_WARNING(Render_Vulkan,
                    "PERF-032: shader store: {} programs looked up, {} stored permutations "
                    "listed, {} entries of another version skipped, {} refused by the walker "
                    "storage (FIX-SGT-094)",
                    programs, listed, stale, walker_refused_entries);
    }
#endif
}

void PipelineCache::ListStoredPermutations(u64 pgm_hash, Program& program) {
    ApplyStoredListing(ReadStoredListing(pgm_hash), program);
}

// FEAT-GTS-470 phase 3: pipelines another GPU family compiled, made this GPU's stored pipelines, so
// the splash precompile compiles them here before any draw needs them. A stored pipeline key names
// its shaders by HashCombine(program, permutation), and every store numbers its permutations its
// own way; the manifest bridges them: a record is named by the SPIR-V hash its translation made on
// the GPU that recorded it, which is the hash of that GPU's stored SPIR-V for the permutation, and
// pre-translation notes which local permutation each record became (recipe-perms.txt). The other
// family's store is the sibling with the same switches and another store number (v7 for v8).
// Pipelines with helper shaders made for the host (tessellation, rect and quad lists) are left out.
// Once per foreign key count and mapping size (recipe-imports.txt). SHADGT_PIPELINE_RECIPES=0: off.
static std::optional<std::vector<PipelineCache::PipelineRecipe>> ReadPipelineRecipes(
    const std::filesystem::path& file, std::string* switches);
static constexpr char RecipeMagic[8] = {'R', 'Y', 'G', 'T', 'R', 'C', 'P', '1'};

// FIX-SGT-268: the recipe file a store writes, named by this GPU and the store's switches, so a
// store with other switches (a new one, nearly empty) never overwrites another store's list. The
// file of earlier builds, pipelines-<vendor>-<device>.rcp, is still read.
static std::string RecipeFileName(const std::string& switches) {
    return fmt::format("pipelines-{:04x}-{:04x}-{:08x}.rcp", g_manifest_vendor, g_manifest_device,
                       u32(XXH3_64bits(switches.data(), switches.size())));
}

void PipelineCache::ImportForeignPipelines(std::stop_token stop) {
    if (const char* env = std::getenv("SHADGT_PIPELINE_RECIPES"); env && env[0] == '0') return;
    namespace fs = std::filesystem;
    auto& store = Storage::DataBase::Instance();
    if (!store.IsOpened() || EmulatorSettings.IsPipelineCacheArchived()) return;
    const fs::path local = store.StorePath();
    std::error_code ec;
    // "RyGT shader store N (what N is), the switches": the family is before the ')'.
    const auto family = [](const std::string& v) { return v.substr(0, v.find(')') + 1); };
    const auto switches = [](const std::string& v) {
        const auto close = v.find(')');
        return close == std::string::npos ? std::string{} : v.substr(close + 1);
    };
    // PERF-SGT-443: the store's own files are in its pack (a file of earlier builds read too).
    const std::string local_version = store.ReadStoreText("store-version.txt");
    if (local_version.empty()) return;
    std::string base = local.filename().string();
    if (const auto dot = base.rfind(".v"); dot != std::string::npos && dot + 2 < base.size() &&
        std::all_of(base.begin() + dot + 2, base.end(), [](char c) { return c >= '0' && c <= '9'; })) {
        base.resize(dot);
    }
    std::vector<fs::path> foreign;
    for (const auto& entry : fs::directory_iterator(local.parent_path(), ec)) {
        if (!entry.is_directory() || entry.path() == local) continue;
        const auto name = entry.path().filename().string();
        if (name != base && !name.starts_with(base + ".v")) continue;
        const auto version =
            VideoCore::ShaderStoreVersionText(entry.path()).value_or(std::string{});
        if (version.empty() || family(version) == family(local_version) ||
            switches(version) != switches(local_version)) {
            continue;
        }
        foreign.push_back(entry.path());
    }
    // FEAT-GTS-471: the manifest's recipe files from other GPUs (pipelines-<vendor>-<device>.rcp,
    // ExportPipelineRecipes): the shippable source, without the other GPU's store.
    // FIX-SGT-268: this GPU's too, from its other stores. Every switch that changes translations
    // starts a store of its own, empty of pipelines, and a start can't compile a pipeline without
    // its draw's state, which only these recipes hold: with PERF-SGT-257/262/263/264 on, GT Sport's
    // store had 5 stored pipelines and the 22,710 of this GPU's recipe file were never imported.
    // FIX-SGT-312: the file this store writes itself is read too when the store didn't write it: it
    // has no export mark (recipe-export.txt), or one with fewer pipelines than the file lists (an
    // export lists at most the store's pipelines). A store made again under the same name (the first
    // one deleted) has the same switches, so the same file name: it was left out, the store started
    // nearly empty, and its first export wrote the file again with that nearly empty list.
    std::vector<fs::path> recipe_files;
    const std::string own_recipes = RecipeFileName(switches(local_version));
    if (!g_manifest_dir.empty()) {
        for (const auto& entry : fs::directory_iterator(g_manifest_dir, ec)) {
            const auto name = entry.path().filename().string();
            if (name.starts_with("pipelines-") && entry.path().extension() == ".rcp") {
                recipe_files.push_back(entry.path());
            }
        }
    }
    const auto own_recipe_count = [&](const fs::path& file) -> std::optional<u32> {
        std::ifstream in{file, std::ios::binary};
        char magic[8]{};
        u32 length{}, count{};
        in.read(magic, sizeof(magic));
        in.read(reinterpret_cast<char*>(&length), sizeof(length));
        if (!in || std::memcmp(magic, RecipeMagic, 8) != 0 || length > 4096) return std::nullopt;
        in.seekg(length, std::ios::cur);
        in.read(reinterpret_cast<char*>(&count), sizeof(count));
        if (!in) return std::nullopt;
        return count;
    };
    if (const auto own = std::ranges::find_if(recipe_files, [&](const fs::path& file) {
            return file.filename().string() == own_recipes;
        });
        own != recipe_files.end()) {
        // The export's mark: "<store pipelines> <records> <mapped permutations>".
        const std::string exported = store.ReadStoreText("recipe-export.txt");
        unsigned long long exported_keys{};
        const bool has_mark = std::sscanf(exported.c_str(), "%llu", &exported_keys) == 1;
        const auto listed = own_recipe_count(*own);
        if (!listed || (has_mark && exported_keys >= *listed)) recipe_files.erase(own);
    }
    if (foreign.empty() && recipe_files.empty()) return;
    std::unordered_map<u64, size_t> local_perm; // HashCombine(program, record SPIR-V hash)
    {
        std::istringstream in{store.ReadStoreText("recipe-perms.txt")};
        std::string line;
        while (std::getline(in, line)) {
            unsigned long long pgm{}, spv{}, perm{};
            if (std::sscanf(line.c_str(), "%llx %llx %llu", &pgm, &spv, &perm) == 3) {
                local_perm[HashCombine(u64(pgm), u64(spv))] = size_t(perm);
            }
        }
    }
    if (local_perm.empty()) return;
    const std::string_view marker = "recipe-imports.txt";
    std::string done = store.ReadStoreText(marker);
    const auto append_mark = [&store, marker](const std::string& mark) {
        store.AppendStoreFile(marker, std::span{reinterpret_cast<const u8*>(mark.data()), mark.size()});
    };
    enum class Installed { Imported, Present, Unresolved, Failed };
    // FIX-SGT-097: recipe-perms.txt of a start that ended before its writes names permutations the
    // store doesn't have; a recipe mapped to one is unresolved, not imported.
    const bool check_stored = PretranslateWritesNow();
    std::unordered_map<u64, bool> perm_stored;
    const auto on_disk = [&](u64 perm_hash) {
        if (!check_stored) return true;
        const auto [it, added] = perm_stored.try_emplace(perm_hash, false);
        if (added) {
            it->second = store.Exists(Storage::BlobType::ShaderMeta, fmt::format("{:#018x}", perm_hash));
        }
        return it->second;
    };
    // FEAT-GTS-471: key's shaders, named by program and record SPIR-V hash, renumbered to this
    // store's permutations (recipe-perms.txt) and stored as this GPU's pipeline.
    const auto install = [&](GraphicsPipelineKey& key, GraphicsPipeline::SerializationSupport& sdata,
                             const std::array<std::pair<u64, u64>, MaxShaderStages>& names) {
        for (u32 i = 0; i < MaxShaderStages; ++i) {
            if (key.stage_hashes[i] == 0) continue;
            const auto mapped = local_perm.find(HashCombine(names[i].first, names[i].second));
            if (names[i].first == 0 || mapped == local_perm.end()) return Installed::Unresolved;
            key.stage_hashes[i] = HashCombine(names[i].first, u64{mapped->second});
            if (!on_disk(key.stage_hashes[i])) return Installed::Unresolved;
        }
        const u64 hash = std::hash<GraphicsPipelineKey>{}(key);
        // PERF-SGT-443: through the store, which keeps it in its pack.
        const auto target = fmt::format("g_{:#018x}", hash);
        if (store.Exists(Storage::BlobType::PipelineKey, target)) return Installed::Present;
        return WriteStoredGraphicsPipeline(target, key, sdata) ? Installed::Imported
                                                                : Installed::Failed;
    };
    for (const auto& dir : foreign) {
        // PERF-SGT-443: the other store's pack (read only), and files of earlier builds.
        const Storage::StoreReader reader{dir};
        const auto read_blob = [&reader](const std::string& name) {
            std::vector<u8> bytes;
            if (!reader.Read(name, bytes)) bytes.clear();
            return bytes;
        };
        auto keys = reader.List("g_", ".key");
        const std::string mark = fmt::format("{} {} {}\n", dir.filename().string(), keys.size(),
                                             local_perm.size());
        if (done.find(mark) != std::string::npos) continue; // imported with this mapping already
        // Oldest first: the most recently used ones get the newest files, so the precompile, most
        // recently used first, builds them first.
        std::ranges::sort(keys, [](const auto& a, const auto& b) { return a.second < b.second; });
        struct Stage { u64 pgm{}; u64 spv{}; bool ok{}; };
        std::unordered_map<u64, Stage> stages; // foreign HashCombine(program, permutation)
        u64 imported = 0, present = 0, helpers = 0, unresolved = 0, unreadable = 0;
        for (const auto& [file, time] : keys) {
            if (stop.stop_requested()) return;
            GraphicsPipelineKey key{};
            GraphicsPipeline::SerializationSupport sdata{};
            if (!LoadStoredGraphicsPipeline(read_blob(file), key, sdata)) {
                ++unreadable;
                continue;
            }
            if (!sdata.tcs.empty() || !sdata.tes.empty() || !sdata.fragment.empty()) {
                ++helpers;
                continue;
            }
            std::array<std::pair<u64, u64>, MaxShaderStages> names{};
            for (u32 i = 0; i < MaxShaderStages; ++i) {
                const u64 foreign_hash = key.stage_hashes[i];
                if (foreign_hash == 0) continue;
                auto it = stages.find(foreign_hash);
                if (it == stages.end()) {
                    Stage stage{};
                    u64 pgm{};
                    size_t perm{};
                    if (PeekShaderMeta(read_blob(fmt::format("{:#018x}.meta", foreign_hash)), pgm,
                                       perm) &&
                        HashCombine(pgm, u64{perm}) == foreign_hash) {
                        const auto spv = read_blob(fmt::format("{:#018x}_{}.spv", pgm, perm));
                        if (!spv.empty()) {
                            stage = {pgm, XXH3_64bits(spv.data(), spv.size()), true};
                        }
                    }
                    it = stages.emplace(foreign_hash, stage).first;
                }
                if (it->second.ok) names[i] = {it->second.pgm, it->second.spv};
            }
            switch (install(key, sdata, names)) {
            case Installed::Imported: ++imported; break;
            case Installed::Present: ++present; break;
            case Installed::Unresolved: ++unresolved; break;
            case Installed::Failed: break;
            }
        }
        LOG_WARNING(Render_Vulkan, "FEAT-GTS-470: {} pipelines from {} made this GPU's: {} imported, "
                    "{} present already, {} with host helper shaders, {} with a shader no record "
                    "maps here, {} unreadable", keys.size(), dir.filename().string(), imported, present,
                    helpers, unresolved, unreadable);
        done += mark;
        append_mark(mark);
    }
    for (const auto& file : recipe_files) {
        if (stop.stop_requested()) return;
        std::string their_switches;
        auto recipes = ReadPipelineRecipes(file, &their_switches);
        if (!recipes) {
            LOG_WARNING(Render_Vulkan, "FEAT-GTS-471: {} not read (another format)",
                        file.filename().string());
            continue;
        }
        const bool own = file.filename().string() == own_recipes; // FIX-SGT-312
        const std::string mark = fmt::format("{} {} {}\n", file.filename().string(), recipes->size(),
                                             local_perm.size());
        if (done.find(mark) != std::string::npos) continue;
        u64 imported = 0, present = 0, unresolved = 0, unreadable = 0;
        for (auto& recipe : *recipes) {
            GraphicsPipelineKey key{};
            GraphicsPipeline::SerializationSupport sdata{};
            if (!LoadStoredGraphicsPipeline(std::move(recipe.pipeline), key, sdata)) {
                ++unreadable;
                continue;
            }
            switch (install(key, sdata, recipe.names)) {
            case Installed::Imported: ++imported; break;
            case Installed::Present: ++present; break;
            case Installed::Unresolved: ++unresolved; break;
            case Installed::Failed: break;
            }
        }
        LOG_WARNING(Render_Vulkan, "FEAT-GTS-471: {} recipes from {} made this GPU's: {} imported, "
                    "{} present already, {} with a shader no record maps here, {} unreadable{}",
                    recipes->size(), file.filename().string(), imported, present, unresolved,
                    unreadable,
                    own ? " (FIX-SGT-312: this store's own list, which it didn't write)"
                    : their_switches == switches(local_version)
                        ? ""
                        : " (FIX-SGT-268: from a store with other switches)");
        done += mark;
        append_mark(mark);
    }
}

// FEAT-GTS-471: the manifest's pipeline recipes, this GPU's stored pipelines with their shaders
// named as the records name them (program hash, record SPIR-V hash) instead of by this store's
// permutations, in <serial>.manifest/pipelines-<vendor>-<device>.rcp. A recipe is a pipeline key
// file (draw state, vertex inputs, multisampling: no code) and those names; another GPU imports
// them (ImportForeignPipelines) once its pre-translation has made the records' translations.
// Pipelines with helper shaders made for the host are left out. Written after the splash
// precompile, at low priority, when the store's pipeline count or the records changed.
// FIX-SGT-135: the key file's bytes that nothing reads (free table slots, padding) are zeroed:
// they were this PC's memory. A file that can't be told apart that way is left out.
//
// File: "RYGTRCP1", u32 switches length, the store's switches, u32 count, then per recipe
// MaxShaderStages (u64 program, u64 SPIR-V hash) pairs (0 for none), u32 length, key file bytes.

// FIX-SGT-268: a file from a store with other switches is read too (its switches are returned in
// *switches). Those switches change only translations; a recipe's key holds the draw's state, and
// its shaders are named by record and mapped to this store's own translations (recipe-perms.txt).
// A recipe whose state a switch did change makes a pipeline no draw asks for: a build too many,
// never a wrong pipeline.
static std::optional<std::vector<PipelineCache::PipelineRecipe>> ReadPipelineRecipes(
    const std::filesystem::path& file, std::string* switches) {
    std::ifstream in{file, std::ios::binary};
    if (!in) return std::nullopt;
    const auto get = [&](auto& value) {
        in.read(reinterpret_cast<char*>(&value), sizeof(value));
        return bool(in);
    };
    char magic[8]{};
    u32 length{};
    if (!get(magic) || std::memcmp(magic, RecipeMagic, 8) != 0 || !get(length) || length > 4096) {
        return std::nullopt;
    }
    std::string theirs(length, '\0');
    in.read(theirs.data(), length);
    u32 count{};
    if (!in || !get(count)) return std::nullopt;
    if (switches) *switches = std::move(theirs);
    std::vector<PipelineCache::PipelineRecipe> recipes;
    recipes.reserve(std::min<u32>(count, 1u << 20));
    for (u32 r = 0; r < count; ++r) {
        PipelineCache::PipelineRecipe recipe;
        for (auto& [pgm, spv] : recipe.names) {
            if (!get(pgm) || !get(spv)) return std::nullopt;
        }
        if (!get(length) || length > (1u << 20)) return std::nullopt;
        recipe.pipeline.resize(length);
        in.read(reinterpret_cast<char*>(recipe.pipeline.data()), length);
        if (!in) return std::nullopt;
        recipes.push_back(std::move(recipe));
    }
    return recipes;
}

void PipelineCache::ExportPipelineRecipes(std::stop_token stop) {
    namespace fs = std::filesystem;
    auto& store = Storage::DataBase::Instance();
    if (g_manifest_dir.empty() || !store.IsOpened() || EmulatorSettings.IsPipelineCacheArchived()) {
        return;
    }
    std::error_code ec;
    std::string switches;
    {
        const std::string version = store.ReadStoreText("store-version.txt"); // PERF-SGT-443
        const auto close = version.find(')');
        if (close == std::string::npos) return;
        switches = version.substr(close + 1);
    }
    // The records this manifest has: <program>-<SPIR-V hash>.rec.
    std::unordered_set<u64> records;
    for (const auto& entry : fs::directory_iterator(g_manifest_dir, ec)) {
        unsigned long long pgm{}, spv{};
        const auto name = entry.path().filename().string();
        if (entry.path().extension() == ".rec" &&
            std::sscanf(name.c_str(), "%16llx-%16llx.rec", &pgm, &spv) == 2) {
            records.insert(HashCombine(u64(pgm), u64(spv)));
        }
    }
    // Permutations pre-translated from other GPUs' records are named by those records.
    std::unordered_map<u64, u64> record_of_perm; // HashCombine(program, permutation) -> SPIR-V hash
    {
        std::istringstream in{store.ReadStoreText("recipe-perms.txt")};
        std::string line;
        while (std::getline(in, line)) {
            unsigned long long pgm{}, spv{}, perm{};
            if (std::sscanf(line.c_str(), "%llx %llx %llu", &pgm, &spv, &perm) == 3 &&
                records.contains(HashCombine(u64(pgm), u64(spv)))) {
                record_of_perm[HashCombine(u64(pgm), u64(perm))] = u64(spv);
            }
        }
    }
    // PERF-SGT-443: the store's pipelines and translations through the store (its pack).
    const auto load = [&store](Storage::BlobType type, const std::string& name) {
        std::vector<u8> bytes;
        store.Load(type, name, bytes);
        return bytes;
    };
    std::vector<std::pair<std::string, fs::file_time_type>> keys;
    for (auto& [name, time] : store.ListBlobs(Storage::BlobType::PipelineKey)) {
        if (name.starts_with("g_")) keys.emplace_back(std::move(name), time);
    }
    const auto target = g_manifest_dir / RecipeFileName(switches); // FIX-SGT-268
    const std::string_view marker = "recipe-export.txt";
    // FIX-SGT-135: a recipe file exported before the zeroing has another mark: written again once.
    const std::string mark = fmt::format("{} {} {} FIX-SGT-135", keys.size(), records.size(),
                                         record_of_perm.size());
    if (store.ReadStoreText(marker) == mark && fs::exists(target, ec)) {
        return;
    }
    const auto start_time = std::chrono::steady_clock::now();
    // Oldest first, as the store's files: an import keeps the order (ImportForeignPipelines).
    std::ranges::sort(keys, [](const auto& a, const auto& b) { return a.second < b.second; });
    struct Name { u64 pgm{}; u64 spv{}; bool ok{}; };
    std::unordered_map<u64, Name> names; // HashCombine(program, permutation)
    std::vector<u8> out;
    const auto put = [&out](const auto& value) {
        const auto* bytes = reinterpret_cast<const u8*>(&value);
        out.insert(out.end(), bytes, bytes + sizeof(value));
    };
    out.insert(out.end(), RecipeMagic, RecipeMagic + 8);
    put(u32(switches.size()));
    out.insert(out.end(), switches.begin(), switches.end());
    const size_t count_at = out.size();
    put(u32{0});
    u32 written = 0, helpers = 0, unnamed = 0, uncleared = 0;
    for (const auto& [file, time] : keys) {
        if (stop.stop_requested()) return;
        auto blob = load(Storage::BlobType::PipelineKey, file);
        GraphicsPipelineKey key{};
        GraphicsPipeline::SerializationSupport sdata{};
        if (!LoadStoredGraphicsPipeline(std::vector<u8>{blob}, key, sdata)) continue;
        if (!sdata.tcs.empty() || !sdata.tes.empty() || !sdata.fragment.empty()) {
            ++helpers;
            continue;
        }
        if (!ClearStoredPipelineSlack<GraphicsPipelineKey>(blob, sdata)) { // FIX-SGT-135
            ++uncleared;
            continue;
        }
        std::array<std::pair<u64, u64>, MaxShaderStages> stage_names{};
        bool ok = true;
        for (u32 i = 0; ok && i < MaxShaderStages; ++i) {
            const u64 stage_hash = key.stage_hashes[i];
            if (stage_hash == 0) continue;
            auto it = names.find(stage_hash);
            if (it == names.end()) {
                Name name{};
                u64 pgm{};
                size_t perm{};
                if (PeekShaderMeta(load(Storage::BlobType::ShaderMeta, fmt::format("{:#018x}", stage_hash)),
                                   pgm, perm) &&
                    HashCombine(pgm, u64{perm}) == stage_hash) {
                    // Recorded here: the record is named by this store's SPIR-V.
                    const auto spv =
                        load(Storage::BlobType::ShaderBinary, fmt::format("{:#018x}_{}", pgm, perm));
                    const u64 spv_xxh = spv.empty() ? 0 : XXH3_64bits(spv.data(), spv.size());
                    if (spv_xxh && records.contains(HashCombine(pgm, spv_xxh))) {
                        name = {pgm, spv_xxh, true};
                    } else if (const auto r = record_of_perm.find(stage_hash);
                               r != record_of_perm.end()) {
                        name = {pgm, r->second, true};
                    }
                }
                it = names.emplace(stage_hash, name).first;
            }
            ok = it->second.ok;
            stage_names[i] = {it->second.pgm, it->second.spv};
        }
        if (!ok) {
            ++unnamed;
            continue;
        }
        for (const auto& [pgm, spv] : stage_names) {
            put(pgm);
            put(spv);
        }
        put(u32(blob.size()));
        out.insert(out.end(), blob.begin(), blob.end());
        ++written;
    }
    std::memcpy(out.data() + count_at, &written, sizeof(written));
    auto temp = target;
    temp += ".tmp";
    {
        std::ofstream file{temp, std::ios::binary | std::ios::trunc};
        file.write(reinterpret_cast<const char*>(out.data()), std::streamsize(out.size()));
        if (!file) return;
    }
    fs::rename(temp, target, ec);
    if (ec) return;
    store.WriteStoreFile(marker, std::span{reinterpret_cast<const u8*>(mark.data()), mark.size()});
    LOG_WARNING(Render_Vulkan, "FEAT-GTS-471: {} pipeline recipes written to {} ({} KB) in {:.1f} s; "
                "{} with host helper shaders, {} with a shader no record names, {} whose unread bytes "
                "could not be told apart (FIX-SGT-135)",
                written, target.filename().string(), out.size() / 1024,
                std::chrono::duration<double>(std::chrono::steady_clock::now() - start_time).count(),
                helpers, unnamed, uncleared);
}

} // namespace Vulkan
