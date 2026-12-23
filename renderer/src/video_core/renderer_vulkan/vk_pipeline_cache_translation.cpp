// REFACTOR-SGT-308: PipelineCache's stored use and translation jobs, moved from vk_pipeline_cache.cpp.
#include "video_core/renderer_vulkan/vk_pipeline_cache_internal.h"

namespace Vulkan {

// FEAT-GTS-470: with recording on (SHADGT_MANIFEST_RECORD=1; off by default since FIX-SGT-364),
// every translation and every stored one a draw first uses gets a record, so the manifest covers
// what was played and a pre-translation after a renderer or driver update, here or on another GPU,
// misses less.
// PERF-GTS-502 (SHADGT_FRONTEND_SPLIT, on unless 0): the command thread translates a shader only
// as far as the passes that read the game's memory; the worker does the rest before its SPIR-V.
static bool FrontendSplitOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_FRONTEND_SPLIT");
        return !(env && env[0] == '0');
    }();
    return on;
}

// FEAT-GTS-470: with recording on (SHADGT_MANIFEST_RECORD=1; off by default since FIX-SGT-364), a
// draw's first use of a stored translation records it too. A record was written only when a
// translation was made, so translations stored before recording began never got one (665 of the
// RTX 4070's 10,670 stored programs; a Radeon replaying its manifest then translated 421 of them in
// game). The frontend runs
// once under this draw's state for its guest reads; its result is dropped. Command thread, record
// mode only. The SPIR-V hash is the stored binary's, so verification compares against it.
void PipelineCache::RecordStoredUse(HwStage hw_stage, SwStage sw_stage,
                                    const Shader::ShaderParams& params,
                                    const Shader::RuntimeInfo& runtime_info,
                                    const Shader::Backend::Bindings& start, size_t perm_idx) {
    if (!ManifestRecordOn() || g_manifest_dir.empty() || regs_override ||
        sw_stage == Shader::SwStage::Geometry) {
        return;
    }
    // With recording on, play pays for it: at most ~2 ms of these per 16 ms on the command thread.
    // A shader over the budget is recorded at a later use (this one or the next session's), so
    // nothing is lost, only spread out.
    using namespace std::chrono;
    static steady_clock::time_point window{};
    static microseconds spent{};
    const auto now = steady_clock::now();
    if (now - window > milliseconds{16}) {
        window = now;
        spent = microseconds{0};
    }
    if (spent >= milliseconds{2}) return;
    SCOPE_EXIT { spent += duration_cast<microseconds>(steady_clock::now() - now); };
    static std::unordered_set<u64> looked_at;
    if (!looked_at.insert(HashCombine(params.hash, u64{perm_idx})).second) return;
    std::vector<u32> stored_spv;
    try {
        Storage::DataBase::Instance().Load(Storage::BlobType::ShaderBinary,
                                           fmt::format("{:#018x}_{}", params.hash, perm_idx),
                                           stored_spv);
    } catch (const std::exception&) {
        return;
    }
    if (stored_spv.empty()) return;
    const u64 spv_xxh = XXH3_64bits(stored_spv.data(), stored_spv.size() * sizeof(u32));
    std::error_code ec;
    if (std::filesystem::exists(
            g_manifest_dir / fmt::format("{:016x}-{:016x}.rec", params.hash, spv_xxh), ec)) {
        return; // recorded already
    }
    try {
        Common::RecoverableScope recoverable;
        // As QueueTranslation: the code and the fetch shader from snapshots, so the read log
        // holds only data (descriptors, the SRT walker's output) and never code.
        std::vector<u32> code{params.code.begin(), params.code.end()};
        std::array<u32, Shader::ShaderParams::NumShaderUserData> user_data{};
        std::ranges::copy(params.user_data, user_data.begin());
        std::vector<Common::FetchCodeSnapshot> fetch_code;
        const auto read = [](uintptr_t address, u32& word) {
#ifdef RYTY_GPU
            return Core::RytyMemory::GuardedCopy(&word, reinterpret_cast<const void*>(address),
                                                sizeof(word));
#else
            std::memcpy(&word, reinterpret_cast<const void*>(address), sizeof(word));
            return true;
#endif
        };
        const auto length = [](u32 word) -> u32 {
            using Shader::Gcn::InstEncoding;
            switch (Shader::Gcn::GetInstructionEncoding(word)) {
            case InstEncoding::MUBUF:
            case InstEncoding::MTBUF: return 2;
            case InstEncoding::SOP1:
            case InstEncoding::SMRD:
            case InstEncoding::VOP2:
            case InstEncoding::SOPP:
            case InstEncoding::VOP1: return 1;
            default: return 0;
            }
        };
        if (!Common::SnapshotFetchPrograms(code, user_data, read, length, fetch_code)) return;
        const Shader::ShaderParams owned{
            .user_data = std::span<const u32, Shader::ShaderParams::NumShaderUserData>{user_data},
            .code = code, .hash = params.hash,
        };
        Shader::Info info{hw_stage, sw_stage, owned};
        const char* pin_fetch = std::getenv("SHADGT_PIN_FETCH_SHARPS");
        info.pin_fetch_sharps = !pin_fetch || pin_fetch[0] != '0';
        info.pgm_base = params.Base();
        auto compiled_runtime = runtime_info;
        Shader::Pools pools;
        Common::GuestReadLog read_log;
        const auto* previous_fetch = Shader::t_fetch_code_snapshots;
        auto* const previous_log = Common::t_guest_read_log;
        {
            SCOPE_EXIT {
                Shader::t_fetch_code_snapshots = previous_fetch;
                Common::t_guest_read_log = previous_log;
            };
            Shader::t_fetch_code_snapshots = &fetch_code;
            Common::t_guest_read_log = &read_log;
            [[maybe_unused]] const auto program =
                Shader::TranslateProgram(code, pools, info, compiled_runtime, profile);
        }
        ManifestRecord rec;
        rec.hw_stage = u32(hw_stage);
        rec.sw_stage = u32(sw_stage);
        rec.hash = params.hash;
        rec.code_words = u32(code.size());
        rec.code_xxh = XXH3_64bits(code.data(), code.size() * sizeof(u32));
        rec.spv_xxh = spv_xxh;
        rec.runtime_info = runtime_info;
        rec.user_data = user_data;
        rec.start = start;
        rec.code_base = params.Base();
        if (info.has_fetch_shader) {
            rec.has_fetch_data = true;
            rec.fetch_ok = info.translated_fetch_shader != nullptr;
            if (const auto& fetch = info.translated_fetch_shader) {
                rec.fetch_size = fetch->size;
                rec.vertex_offset_sgpr = fetch->vertex_offset_sgpr;
                rec.instance_offset_sgpr = fetch->instance_offset_sgpr;
                rec.attributes.assign(fetch->attributes.begin(), fetch->attributes.end());
            }
        }
        rec.pinned = info.pinned_fetch_sharps;
        rec.spans = std::move(read_log.spans);
        rec.bytes = std::move(read_log.bytes);
        WriteManifestRecord(rec, code, {});
        static u64 recorded = 0;
        if (++recorded <= 3 || recorded % 100 == 0) {
            LOG_INFO(Render_Vulkan, "FEAT-GTS-470: {} stored translations recorded on first use",
                     recorded);
        }
    } catch (const Common::RecoverableFailure&) {
    } catch (const std::exception& e) {
        LOG_WARNING(Render_Vulkan, "FEAT-GTS-470: stored translation not recorded: {}", e.what());
    }
}

bool PipelineCache::WalkerTranslationAllowed(u64 pgm_hash, HwStage hw_stage) {
    if (!WalkerMemoEnabled()) return true;
    const auto refused = walker_refused.find(HashCombine(pgm_hash, u64(hw_stage)));
    const bool refused_before = refused != walker_refused.end();
    const bool may_fit = refused_before && Shader::SrtWalkerMayFit(refused->second);
    const auto now = std::chrono::steady_clock::now();
    const auto gate = DecideWalkerGate(refused_before, may_fit, Shader::SrtWalkerStorageAtWall(),
                                       walker_wall, now);
    if (gate == WalkerGate::Translate) {
        walker_attempt = now;
        return true;
    }
    ++(gate == WalkerGate::SkipRefused ? walker_skips : walker_wall_skips);
    if (now - walker_report >= std::chrono::seconds{5}) {
        std::string null_draws;
#ifdef SHADGT_DIAGNOSTICS
        auto& n = g_null_draws;
        const double lookup_ms = n.LookupMs(now);
        null_draws = fmt::format(
            "; {} draws found no pipeline in {:.1f} s, their lookups {:.1f} ms in all ({:.1f} us each)",
            n.count, std::chrono::duration<double>(now - n.since).count(), lookup_ms,
            n.count ? lookup_ms * 1000.0 / double(n.count) : 0.0);
        n = {};
#endif
        LOG_WARNING(Render_Vulkan,
                    "FIX-SGT-094: translations skipped for the SRT walker storage in {:.1f} s: {} "
                    "of refused shaders, {} for the wall's budget ({} shaders wait for room, {} "
                    "stored permutations refused so far); their draws are skipped{}",
                    std::chrono::duration<double>(now - walker_report).count(),
                    std::exchange(walker_skips, 0), std::exchange(walker_wall_skips, 0),
                    walker_refused.size(), walker_refused_entries, null_draws);
        walker_report = now;
    }
    ShaderCapture::NoteRefusedTranslation(); // FEAT-SGT-314: a recording tour part misses it
    return false;
}

void PipelineCache::NoteWalkerRefused(u64 pgm_hash, HwStage hw_stage, size_t bytes) {
    const auto now = std::chrono::steady_clock::now();
    ChargeWalkerWall(walker_wall, walker_attempt, now);
    if (!WalkerMemoEnabled()) return;
    walker_refused[HashCombine(pgm_hash, u64(hw_stage))] = bytes;
    static u64 refusals = 0;
    if (++refusals <= 20 || std::has_single_bit(refusals)) {
        LOG_WARNING(Render_Vulkan,
                    "FIX-SGT-094: {} shader {:#x}: its walker ({} bytes) does not fit in the SRT "
                    "walker storage; translated again once it could ({} refusals, {} shaders "
                    "waiting)",
                    hw_stage, pgm_hash, bytes, refusals, walker_refused.size());
    }
}

void PipelineCache::NoteWalkerTranslated(u64 pgm_hash, HwStage hw_stage) {
    if (!walker_refused.empty()) walker_refused.erase(HashCombine(pgm_hash, u64(hw_stage)));
}

bool PipelineCache::QueueTranslation(HwStage hw_stage, SwStage sw_stage,
                                     const Shader::ShaderParams& params,
                                     const Shader::RuntimeInfo& runtime_info,
                                     const Shader::Backend::Bindings& start, bool speculative) {
#ifndef NDEBUG
    Shader::SrtArenaTrace::OriginScope arena_origin{speculative ? Shader::SrtArenaTrace::Origin::Speculative : Shader::SrtArenaTrace::Origin::Required};
#endif
    static const bool reported=[] { LOG_INFO(Render_Vulkan, "CPU/compiler diagnostic batch mask {} (1 priority, 2 retry, 4 library futures, 8 descriptor hash)", CompileCpuBatchMask()); return true; }();
    (void)reported;
    // FIX-SGT-094: first, before translate_jobs gets an entry for this program (the queue cap
    // below walks the whole map).
    if (!WalkerTranslationAllowed(params.hash, hw_stage)) return false;
    if (ShaderCapture::HoldsTranslations()) return false; // FEAT-SGT-127: a preparation tour runs
    auto& jobs = translate_jobs[params.hash];
    const auto now = std::chrono::steady_clock::now();
    std::erase_if(jobs, [&](const auto& job) {
        if (job->done && job->cancelled) return true;
        if (!job->done || job->module) return false;
        const bool same_inputs = std::ranges::equal(job->user_data, params.user_data);
        return !CompileCpuBatchEnabled(2) || !DelayFailedTranslationRetry(job->retry_after, now, speculative, same_inputs);
    });
    for (const auto& job : jobs) {
        if (MatchesTranslationRequest(*job, hw_stage, sw_stage, runtime_info, start)) {
#ifndef NDEBUG
            ++translate_stats.duplicate;
#endif
            return false;
        }
    }
    // Bound retained frontend pools as well as worker work. A required draw can
    // fall back to the existing synchronous path when the queue is full.
    size_t outstanding{};
    for (const auto& [queued_hash, queued_jobs] : translate_jobs) {
        for (const auto& queued : queued_jobs) outstanding += !queued->done;
    }
    // FIX-SGT-048: a promoted draw's translation (see PromoteTranslations) is queued past the cap;
    // there are only a few of them.
    if (outstanding >= 8 && !(t_promote_skipped && !speculative)) return false;
    auto job = std::make_shared<TranslateJob>(runtime_info);
    job->required = !speculative;
    job->hw_stage = hw_stage;
    job->sw_stage = sw_stage;
    job->hash = params.hash;
    std::ranges::copy(params.user_data, job->user_data.begin());
    job->code_base = params.Base();
    // FIX-160: the worker translates its own copy of the code. The game can release that memory
    // before a worker gets to it, and the read then crashed the worker (under Proton). Translation
    // does not use the code's address (pgm_base is set again when the result is taken).
    job->code_copy.resize(params.code.size());
#ifdef RYTY_GPU
    if (!Core::RytyMemory::GuardedCopy(job->code_copy.data(), params.code.data(),
                                       params.code.size_bytes())) {
        return false; // gone already; translated on the command thread if a draw needs it
    }
#else
    std::ranges::copy(params.code, job->code_copy.begin());
#endif
    job->code = job->code_copy;
    // Capture the separately allocated fetch code before the guest can recycle it.
    // Inline-fetch debugging accepts more instructions than the bounded fetch parser;
    // keep that optional mode on its existing synchronous path.
    if (EmulatorSettings.IsInlineFetchShader()) return false;
    try {
        Common::RecoverableScope recoverable;
        const auto read = [](uintptr_t address, u32& word) {
#ifdef RYTY_GPU
            return Core::RytyMemory::GuardedCopy(&word, reinterpret_cast<const void*>(address),
                                                sizeof(word));
#else
            std::memcpy(&word, reinterpret_cast<const void*>(address), sizeof(word));
            return true;
#endif
        };
        const auto length = [](u32 word) -> u32 {
            using Shader::Gcn::InstEncoding;
            switch (Shader::Gcn::GetInstructionEncoding(word)) {
            case InstEncoding::MUBUF:
            case InstEncoding::MTBUF: return 2;
            case InstEncoding::SOP1:
            case InstEncoding::SMRD:
            case InstEncoding::VOP2:
            case InstEncoding::SOPP:
            case InstEncoding::VOP1: return 1;
            default: return 0;
            }
        };
        if (!Common::SnapshotFetchPrograms(job->code, job->user_data, read, length,
                                           job->fetch_code)) return false;
    } catch (const Common::RecoverableFailure&) {
        return false; // A real draw can retry; no worker may read the rejected pointer.
    }
    job->start = start;
    try {
        Common::RecoverableScope recoverable;
        const Shader::ShaderParams owned_params{
            .user_data = std::span<const u32, Shader::ShaderParams::NumShaderUserData>{job->user_data},
            .code = job->code, .hash = job->hash,
        };
        job->info = std::make_unique<Shader::Info>(hw_stage, sw_stage, owned_params);
        // Pin the draw's vertex descriptors before translation and worker emission.
        const char* pin_fetch = std::getenv("SHADGT_PIN_FETCH_SHARPS");
        job->info->pin_fetch_sharps = !pin_fetch || pin_fetch[0] != '0';
        job->info->pgm_base = job->code_base;
        auto prepared = std::make_shared<OwnedTranslation>(runtime_info);
        const auto* previous_fetch = Shader::t_fetch_code_snapshots;
        SCOPE_EXIT { Shader::t_fetch_code_snapshots = previous_fetch; };
        Shader::t_fetch_code_snapshots = &job->fetch_code;
#ifndef NDEBUG
        const auto preparation_start = std::chrono::steady_clock::now();
#endif
        // PERF-GT7-111 (recording, SHADGT_MANIFEST_RECORD=1): the frontend's guest reads, for the manifest.
        // Not a geometry shader: its copy shader comes as a pointer in RuntimeInfo, which a
        // translation made again outside the draw would read wherever it then points.
        const bool record = ManifestRecordOn() && !g_manifest_dir.empty() &&
                            sw_stage != Shader::SwStage::Geometry;
        Common::GuestReadLog read_log;
        auto* const previous_log = Common::t_guest_read_log;
        if (record) {
            Common::t_guest_read_log = &read_log;
        }
        {
            SCOPE_EXIT { Common::t_guest_read_log = previous_log; };
            // PERF-GTS-502: the part that reads the game's memory here, the rest on the worker.
            prepared->front = Shader::TranslateProgramFront(job->code, prepared->pools, *job->info,
                                                            prepared->compiled_runtime, profile);
            if (!FrontendSplitOn()) {
                prepared->program.emplace(Shader::TranslateProgramBack(std::move(prepared->front)));
            }
        }
        if (record) {
            auto rec = std::make_unique<ManifestRecord>();
            rec->hw_stage = u32(hw_stage);
            rec->sw_stage = u32(sw_stage);
            rec->hash = job->hash;
            rec->code_words = u32(job->code.size());
            rec->code_xxh = XXH3_64bits(job->code.data(), job->code.size_bytes());
            rec->runtime_info = runtime_info;
            rec->user_data = job->user_data;
            rec->start = start;
            rec->code_base = job->code_base;
            if (job->info->has_fetch_shader) {
                // The fetch shader as its description: no fetch code is needed to translate again.
                rec->has_fetch_data = true;
                rec->fetch_ok = job->info->translated_fetch_shader != nullptr;
                if (const auto& fetch = job->info->translated_fetch_shader) {
                    rec->fetch_size = fetch->size;
                    rec->vertex_offset_sgpr = fetch->vertex_offset_sgpr;
                    rec->instance_offset_sgpr = fetch->instance_offset_sgpr;
                    rec->attributes.assign(fetch->attributes.begin(), fetch->attributes.end());
                }
            }
            rec->pinned = job->info->pinned_fetch_sharps;
            rec->spans = std::move(read_log.spans);
            rec->bytes = std::move(read_log.bytes);
            prepared->record = std::move(rec);
        }
        job->retry_direct_only = DirectOnlyRetryInputs(
            job->info->srt_info.walker_func != nullptr, job->info->has_fetch_shader,
            bool(job->info->translated_fetch_shader)) && job->fetch_code.empty();
#ifndef NDEBUG
        job->translate_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - preparation_start).count();
#endif
        job->prepared_translation = std::move(prepared);
        NoteWalkerTranslated(params.hash, hw_stage); // FIX-SGT-094
    } catch (const Shader::SrtStorageFull& full) {
        // FIX-SGT-094: the walker is made here (front end); it was swallowed below, untold, and
        // the next draw made the whole front end again.
        NoteWalkerRefused(params.hash, hw_stage, full.bytes);
        return false;
    } catch (const Common::RecoverableFailure&) {
        return false;
    } catch (const std::bad_alloc&) {
        return false;
    }
    static std::atomic<u32> diag_next_id{}; // DIAG-GT7-073 (port)
    job->diag_id = ++diag_next_id;
    job->diag_ahead = regs_override != nullptr;
    jobs.push_back(job);
    // FIX-SGT-411: counted for the compile notice until a worker has translated (or dropped) it.
    job->new_shader_work.Take();
    try {
        translate_workers->Queue(job);
    } catch (const std::bad_alloc&) {
        jobs.pop_back(); // No worker owns it and no waiter can observe it under the lookup lock.
        return false;
    }
#ifndef NDEBUG
    ++translate_stats.queued;
#endif
    return true;
}

#ifndef NDEBUG
void PipelineCache::LogNewPermutation(const Program& program, Shader::HwStage hw_stage,
                                      const Shader::ShaderParams& params,
                                      const Shader::RuntimeInfo& runtime_info,
                                      const Shader::Backend::Bindings& binding) {
    // DIAG-GT7-013 (port): why a known program gets a new permutation from a worker's translation
    // (each one is a pipeline compile, up to a second, its draws skipped meanwhile), for a draw
    // or a read-ahead state: how the lookup differs from each existing permutation, with the V#
    // of a differing buffer. GetProgram's own "New permutation" line covers the translations
    // made on this thread. Each permutation's info is set to this lookup's user data, as
    // GetProgram's match does.
    if (std::ranges::none_of(program.modules, [](const auto& m) { return bool(m.info); })) {
        return;
    }
    static u64 events = 0;
    const u64 event = ++events;
    if (event > 80 && event % 100 != 0) {
        return;
    }
    std::string reasons;
    u32 listed = 0;
    for (size_t perm_idx = 0; perm_idx < program.modules.size() && listed < 8; ++perm_idx) {
        const auto& permutation = program.modules[perm_idx];
        if (!permutation.info) {
            continue;
        }
        ++listed;
        auto& info = *permutation.info;
        info.pgm_base = params.Base();
        info.user_data = params.user_data;
        info.RefreshFlatBuf();
        const auto spec = Shader::StageSpecialization(info, runtime_info, profile, binding);
        u32 index{};
        const char* reason = permutation.spec.FirstDifference(spec, index);
        reasons += fmt::format(" {}:{}[{}]", perm_idx, reason ? reason : "none", index);
        if (reason && std::string_view{reason}.starts_with("buffer") &&
            index < info.buffers.size()) {
            const auto sharp = info.buffers[index].GetSharp(info);
            std::array<u32, 4> words{};
            std::memcpy(words.data(), &sharp, sizeof(words));
            reasons += fmt::format("(V# {:08x} {:08x} {:08x} {:08x})", words[0], words[1],
                                   words[2], words[3]);
        }
    }
    LOG_WARNING(Render_Vulkan,
                "DIAG-GT7-013: new permutation {} of {}_{:#x} for {}; existing ones differ in:{}",
                event, hw_stage, params.hash, regs_override ? "a read-ahead state" : "a draw",
                reasons);
}
#endif

bool PipelineCache::TakeReadyTranslation(HwStage hw_stage, SwStage sw_stage, u64 hash,
                                         Program& program,
                                         const Shader::ShaderParams& params,
                                         const Shader::RuntimeInfo& runtime_info,
                                         const Shader::Backend::Bindings& binding, bool insert) {
    const auto it = ready_translations.find(hash);
    if (it == ready_translations.end()) {
        return false;
    }
    auto& ready = it.value();
    for (auto job_it = ready.begin(); job_it != ready.end(); ++job_it) {
        auto& job = *job_it;
        // Matched the way GetProgram matches a permutation: its specialization for this lookup.
        auto& info = *job->info;
        info.pgm_base = params.Base();
        info.user_data = params.user_data;
        { Common::PhaseTimer flat_timer{Common::Phase::SelFlatten}; info.RefreshFlatBuf(); }
        // FIX-GT7-024: the lookup's on the right, as GetProgram compares (its bitsets decide).
        if (job->hw_stage != hw_stage || job->sw_stage != sw_stage ||
            job->spec != Shader::StageSpecialization(info, runtime_info, profile, binding)) {
            if (TranslateJobsDiag() && job->hw_stage == hw_stage && job->sw_stage == sw_stage) {
                // DIAG-GT7-073 (port): why it is not this lookup's.
                static std::atomic<u32> logged{};
                if (++logged <= 3000) {
                    u32 index{};
                    const auto spec =
                        Shader::StageSpecialization(info, runtime_info, profile, binding);
                    const char* reason = job->spec.FirstDifference(spec, index);
                    LOG_WARNING(Render_Vulkan, "DIAG-GT7-073: #{} not for this {}: {}[{}]",
                                job->diag_id, regs_override != nullptr ? "read-ahead" : "draw",
                                reason ? reason : "none", index);
                }
            }
            continue;
        }
        if (!insert) {
            return true;
        }
        if (TranslateJobsDiag()) {
            LOG_WARNING(Render_Vulkan, "DIAG-GT7-073: #{} taken by a {}", job->diag_id,
                        regs_override != nullptr ? "read-ahead" : "draw");
        }
#ifndef NDEBUG
        LogNewPermutation(program, hw_stage, params, runtime_info, binding); // DIAG-GT7-013 (port)
#endif
        size_t perm_idx = program.modules.size();
        if (const auto end = stored_perm_end.find(hash); end != stored_perm_end.end()) {
            perm_idx = std::max(perm_idx, end->second);
        }
        perm_idx = UnoccupiedShaderSlot(hash, perm_idx);
        const u64 perm_hash = HashCombine(hash, perm_idx);
        RegisterShaderMeta(info, job->spec.fetch_shader_data, job->spec, perm_hash, perm_idx);
        const u64 spv_hash = XXH3_64bits(job->spv.data(), job->spv.size() * sizeof(u32));
        Vulkan::SetObjectName(instance.GetDevice(), job->module,
                              GetShaderName(job->hw_stage, hash, perm_idx));
        job->info->new_this_session = true; // FIX-SGT-411
        program.InsertPermut(job->module, std::move(job->spec), std::move(job->info), perm_idx);
        program.modules[perm_idx].spv_hash = spv_hash;
        RegisterShaderBinary(std::move(job->spv), hash, perm_idx);
        ++Common::GetWorkCounters().shaders_compiled;
#ifndef NDEBUG
        ++translate_stats.used;
#endif
        ready.erase(job_it);
        if (ready.empty()) {
            ready_translations.erase(it);
        }
        return true;
    }
    return false;
}

void PipelineCache::NoteRequiredTranslations(u64 hash, HwStage hw_stage, SwStage sw_stage,
                                             const Shader::RuntimeInfo& runtime_info,
                                             const Shader::Backend::Bindings& binding) {
    const auto it = translate_jobs.find(hash);
    if (it == translate_jobs.end()) return;
    for (const auto& job : it->second) {
        if (!job->done.load() &&
            MatchesTranslationRequest(*job, hw_stage, sw_stage, runtime_info, binding) &&
            std::ranges::find(unlocked_translations, job) == unlocked_translations.end()) {
            translate_workers->Prioritize(job);
            unlocked_translations.push_back(job);
        }
    }
}

void PipelineCache::PromoteTranslations(u64 hash, HwStage hw_stage, SwStage sw_stage,
                                        const Shader::RuntimeInfo& runtime_info,
                                        const Shader::Backend::Bindings& binding) {
    // FIX-SGT-048: as NoteRequiredTranslations, without the wait: the draw stays skipped.
    t_promote_stop = "the translation of its shaders";
    t_promote_hash = hash;
    const auto it = translate_jobs.find(hash);
    if (it == translate_jobs.end()) {
        t_promote_stop = "the translation of its shaders (not queued)";
        return;
    }
    for (const auto& job : it->second) {
        if (!job->done.load() &&
            MatchesTranslationRequest(*job, hw_stage, sw_stage, runtime_info, binding)) {
            translate_workers->Prioritize(job);
        }
    }
}

bool PipelineCache::HarvestTranslations(u64 hash, bool wait, HwStage hw_stage, SwStage sw_stage,
                                       const Shader::RuntimeInfo& runtime_info,
                                       const Shader::Backend::Bindings& binding, bool budgeted) {
    const auto it = translate_jobs.find(hash);
    if (it == translate_jobs.end()) {
        return true;
    }
    bool in_time = true; // PERF-GT7-115
    auto& jobs = it.value();
    if (wait && t_required_lookup_lock && UnlockedShadersEnabled() && !regs_override &&
        !force_legacy && !fallback_nested && PreservesDepthOutput()) {
        NoteRequiredTranslations(hash, hw_stage, sw_stage, runtime_info, binding);
        wait = false;
    }
    if (wait) {
        const auto wait_start = std::chrono::steady_clock::now();
        bool hs_waited = false; // PERF-GT7-115
#ifndef NDEBUG
        bool waited = false;
        u32 stage = 7;        // DIAG-GT7-123 (port)
        bool dropped = false; // DIAG-GT7-123 (port): taken off the queue as too old
#endif
        for (const auto& job : jobs) {
            if (MatchesTranslationRequest(*job, hw_stage, sw_stage, runtime_info, binding) &&
                !job->done) {
                // As CompileModule: the game never sees a PS4 wait for a shader.
                Common::GuestClock::CompilePause hold{Common::GuestClock::HoldSite::TranslationJob};
                // PERF-GTS-494: a thread waits for this translation: the compiles' jobs taken
                // meanwhile run at normal priority (one already running keeps its own).
                Common::SetCompileCoresWide(true);
                SCOPE_EXIT { Common::SetCompileCoresWide(false); };
                RYDIAG_SCOPE(ShaderCompile, hash);
                // The draw needs this shader now; don't wait behind speculative work.
                if (CompileCpuBatchEnabled(1)) translate_workers->Prioritize(job);
                std::unique_lock lk{job->mutex};
                hs_waited |= job->sw_stage == SwStage::TessellationControl;
#ifndef NDEBUG
                waited = true;
#endif
                if (budgeted) {
                    // PERF-GT7-115: no longer than what is left of the window's budget.
                    const auto left = HsWaitBudget() - HsWindow().used;
                    if (left <= std::chrono::steady_clock::duration::zero() ||
                        !job->cv.wait_for(lk, left, [&] { return job->done.load(); })) {
                        in_time = false;
                        break;
                    }
                } else {
                    job->cv.wait(lk, [&] { return job->done.load(); });
                }
#ifndef NDEBUG
                stage = std::min<u32>(u32(job->sw_stage), 7);
                dropped |= job->cancelled;
#endif
            }
        }
        if (hs_waited) {
            HsWindow().used += std::chrono::steady_clock::now() - wait_start; // PERF-GT7-115
        }
#ifndef NDEBUG
        if (waited) {
            ++translate_stats.waited;
            const double ms = std::chrono::duration<double, std::milli>(
                                  std::chrono::steady_clock::now() - wait_start)
                                  .count();
            translate_stats.wait_ms += ms;
            // DIAG-GT7-123 (port): the waits by stage, and why they waited.
            ++translate_stats.waited_stage[stage];
            translate_stats.wait_ms_stage[stage] += ms;
            const auto writer = code_writes_memory.find(hash);
            translate_stats.waited_writer += writer != code_writes_memory.end() && writer->second;
            translate_stats.waited_forced += force_wait;
            translate_stats.waited_shaders += wait_for_shaders;
            translate_stats.waited_dropped += dropped;
        }
#endif
    }
    auto& ready = ready_translations[hash];
    const auto now = std::chrono::steady_clock::now();
    std::erase_if(jobs, [&](const std::shared_ptr<TranslateJob>& job) {
        if (!job->done) {
            return false;
        }
        if (job->cancelled) {
            if (TranslateJobsDiag()) {
                LOG_WARNING(Render_Vulkan, "DIAG-GT7-073: #{} too old", job->diag_id);
            }
            return true;
        }
        if (!job->info || !job->module) {
            if (!job->failure_reported) {
#ifndef NDEBUG
                ++translate_stats.failed;
#endif
                job->failure_reported = true;
            }
            // Keep a brief negative result only for optional draws. Required
            // dependencies still retry/fall back, and changed user data bypasses it.
            return !CompileCpuBatchEnabled(2) || !DelayFailedTranslationRetry(job->retry_after, now, !wait, true);
        }
#ifndef NDEBUG
        translate_stats.translate_ms += job->translate_ms;
#endif
        // Tessellation keys were captured on the translating worker, not from
        // whatever the guest wrote to the constant buffer before harvesting.
        // Every stage key was captured from the owned compilation inputs on the worker.
        job->info->pinned_fetch_sharps.clear();
        job->info->pin_fetch_sharps = false;
        job->ready_since = now;
        ready.push_back(job);
        return true;
    });
    if (jobs.empty()) {
        translate_jobs.erase(it);
    }
    // Translations no draw took within 30 s came from states that were not drawn.
    std::erase_if(ready, [&](const std::shared_ptr<TranslateJob>& job) {
        if (now - job->ready_since < std::chrono::seconds{30} && ready.size() <= 32) {
            return false;
        }
        if (TranslateJobsDiag()) {
            LOG_WARNING(Render_Vulkan, "DIAG-GT7-073: #{} expired", job->diag_id); // (port)
        }
        ForgetModuleCode(instance.GetDevice(), job->module);
        instance.GetDevice().destroyShaderModule(job->module);
#ifndef NDEBUG
        ++translate_stats.expired;
#endif
        return true;
    });
#ifndef NDEBUG
    auto& stats = translate_stats;
    if (now - stats.since >= std::chrono::seconds{2}) {
        if (stats.queued + stats.used != 0) {
            LOG_WARNING(Render_Vulkan,
                        "FIX-078 shader translation in {:.1f} s: {} queued, {} used by draws "
                        "({:.1f} ms of translation done off this thread), {} never drawn, {} "
                        "duplicates, {} failed; {} draws waited for one ({:.1f} ms)",
                        std::chrono::duration<double>(now - stats.since).count(), stats.queued,
                        stats.used, stats.translate_ms, stats.expired, stats.duplicate,
                        stats.failed, stats.waited, stats.wait_ms);
            if (stats.waited != 0) {
                // DIAG-GT7-123 (port)
                std::string by_stage;
                static constexpr const char* names[8] = {"fs", "hs", "ds", "vs", "gs", "cs",
                                                         "?", "?"};
                for (u32 i = 0; i < 8; ++i) {
                    if (stats.waited_stage[i] != 0) {
                        by_stage += fmt::format(" {} {}/{:.0f} ms", names[i], stats.waited_stage[i],
                                                stats.wait_ms_stage[i]);
                    }
                }
                LOG_WARNING(Render_Vulkan,
                            "DIAG-GT7-123: waits by stage:{}; memory writers {}, forced {}, "
                            "wait-for-shaders {}, dropped as too old {}",
                            by_stage, stats.waited_writer, stats.waited_forced,
                            stats.waited_shaders, stats.waited_dropped);
            }
            if (const u64 skipped = std::exchange(HsWindow().skipped, 0); skipped != 0) {
                LOG_WARNING(Render_Vulkan,
                            "PERF-GT7-115: {} tessellated draws skipped past the hull shader "
                            "wait budget",
                            skipped);
            }
        }
        stats = {};
        stats.since = now;
    }
#endif
    return in_time;
}

} // namespace Vulkan
