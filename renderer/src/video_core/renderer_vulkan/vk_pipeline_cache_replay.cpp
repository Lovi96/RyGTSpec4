// REFACTOR-SGT-308: PipelineCache's replayed translations and the store tests, moved from vk_pipeline_cache.cpp.
#include "video_core/renderer_vulkan/vk_pipeline_cache_internal.h"

namespace Vulkan {


// PB-1: one stored shader translated again outside the game, from its program's bytes and the
// shader record. False when it could not be translated.
bool ReplayTranslate(const Shader::Profile& profile, Shader::Pools& pools,
                     const std::vector<u8>& program, const Shader::Info& stored,
                     const Shader::StageSpecialization& spec, std::vector<u32>& spv,
                     const std::function<void(const Shader::Info&)>& inspect = {}) {
    if (program.size() < 64 || stored.flattened_ud_buf.size() < 16) {
        return false;
    }
    const u8* footer = program.data() + program.size() - 32;
    u32 bits;
    std::memcpy(&bits, footer + 8, 4);
    const u32 length = bits >> 8;
    if (length == 0 || length > program.size() - 32) {
        return false;
    }
    std::vector<u32> code((program.size() + 3) / 4);
    std::memcpy(code.data(), program.data(), program.size());
    std::array<u32, Shader::ShaderParams::NumShaderUserData> user_data{};
    std::copy_n(stored.flattened_ud_buf.begin(), user_data.size(), user_data.begin());
    const Shader::ShaderParams params{
        .user_data = std::span<const u32, Shader::ShaderParams::NumShaderUserData>{user_data},
        .code = std::span<const u32>{code.data(), length / sizeof(u32)},
        .hash = stored.pgm_hash,
    };
    Shader::Info info(stored.hw_stage, stored.sw_stage, params);
    // The vertex attribute V#s, from what the record kept of them (number class, swizzle).
    std::vector<std::array<u32, 4>> sharps;
    for (const auto& attrib : spec.vs_attribs) {
        AmdGpu::Buffer buffer{};
        buffer.base_address = 0x1000;
        buffer.num_records = 1;
        buffer.data_format = 14; // 32_32_32_32
        buffer.num_format = attrib.num_class == AmdGpu::NumberClass::Sint   ? 5
                            : attrib.num_class == AmdGpu::NumberClass::Uint ? 4
                                                                            : 7;
        buffer.dst_sel_x = u32(attrib.dst_select.r);
        buffer.dst_sel_y = u32(attrib.dst_select.g);
        buffer.dst_sel_z = u32(attrib.dst_select.b);
        buffer.dst_sel_w = u32(attrib.dst_select.a);
        auto& out = sharps.emplace_back();
        std::memcpy(out.data(), &buffer, sizeof(buffer));
    }
    // Tessellation constants: the parts translation uses are in the stored runtime info.
    Shader::TessellationDataConstantBuffer tess{};
    if (stored.sw_stage == Shader::SwStage::TessellationControl) {
        tess.ls_stride = spec.runtime_info.sw.tcs.ls_stride;
        tess.hs_cp_stride = spec.runtime_info.sw.tcs.hs_output_cp_stride;
        tess.hs_output_base = spec.runtime_info.sw.tcs.hs_output_base;
    } else if (stored.sw_stage == Shader::SwStage::TessellationEval) {
        tess.hs_cp_stride = spec.runtime_info.sw.tes.hs_output_cp_stride;
    }
    const Shader::ReplayInputs replay{
        .flat = &stored.flattened_ud_buf,
        .fetch = spec.fetch_shader_data.Empty() ? nullptr : &spec.fetch_shader_data,
        .attrib_sharps = &sharps,
        .tess_constants = &tess,
    };
    Shader::t_replay = &replay;
    struct Reset {
        ~Reset() {
            Shader::t_replay = nullptr;
        }
    } reset;
    auto runtime_info = spec.runtime_info;
    auto binding = spec.start;
#ifndef NDEBUG
    Shader::SrtArenaTrace::OriginScope arena_origin{Shader::SrtArenaTrace::Origin::CachedRebuild};
#endif
    try {
        Common::RecoverableScope recoverable;
        const auto ir = Shader::TranslateProgram(params.code, pools, info, runtime_info, profile);
        // PERF-GTS-490: this translation applies this run's learned direct paths (PERF-GTS-479),
        // the record keeps the paths of the run that made it. SPIR-V stored under a record must
        // have the record's paths: one slot without the direct path would read nothing where the
        // record says in place, and a stage without its direct table shifts every later binding.
        // A record that differs stays without SPIR-V (the listing skips it; the game translates
        // the program when it draws it).
        if (info.buffers.size() != stored.buffers.size()) {
            return false;
        }
        for (size_t i = 0; i < info.buffers.size(); ++i) {
            if (info.buffers[i].NoDirect() != stored.buffers[i].NoDirect()) {
                return false;
            }
        }
        spv = Shader::Backend::SPIRV::EmitSPIRV(profile, runtime_info, ir, binding);
        if (inspect) {
            // PB-4: the translation's resources (their sharps come from the record's user data).
            inspect(info);
        }
    } catch (...) {
        return false;
    }
    return true;
}

// PB-1: shader records without their SPIR-V (put in the store by RyGT's Set up, with the
// programs they were made from in <cache>\<serial>-programs) are translated here, on this PC,
// before the stored pipelines are built.
void PipelineCache::RebuildFromPrograms() {
    const auto& serial = Common::ElfInfo::Instance().GameSerial();
    const auto dir = Common::FS::GetUserPath(Common::FS::PathType::CacheDir) /
                     (std::string{serial} + "-programs");
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) {
        return;
    }
    // PERF-SGT-432: with no program in the folder nothing can be translated, so the store's
    // records are not read (GT7's 208,786 records are 3 GB, about 2 minutes under the splash
    // screen from a cold disk).
    bool has_program = false;
    for (std::filesystem::directory_iterator it{dir, ec}, end; !ec && it != end && !has_program;
         it.increment(ec)) {
        has_program = it->path().extension() == ".bin";
    }
    if (!has_program) {
        LOG_INFO(Render_Vulkan, "PERF-SGT-432: no programs in {}: PB-1 skipped", dir.string());
        return;
    }
    auto& store = Storage::DataBase::Instance();
    const auto start = std::chrono::steady_clock::now();
    const auto metas = store.ListBlobs(Storage::BlobType::ShaderMeta);
    std::atomic<u64> rebuilt = 0, failed = 0, no_program = 0;
    std::atomic<size_t> next = 0;
    // PERF-161: translated on several threads (a first boot with RyGT's shader pack translated
    // 12,590 shaders in 36 s on one). -DisablePerf 161 uses one.
    static const bool parallel = Common::PerfFeatureEnabled(161);
    const u32 threads =
        parallel ? CompilerWorkerBudget::StartupPipelineWorkers(std::thread::hardware_concurrency()) : 1u;
    const auto work = [&] {
        Shader::Pools pools;
        for (size_t i = next++; i < metas.size(); i = next++) {
            const auto& name = metas[i].first;
            std::vector<u8> blob;
            store.Load(Storage::BlobType::ShaderMeta, name, blob);
            Shader::Info info{};
            Shader::StageSpecialization spec{};
            spec.info = &info;
            size_t perm_idx{};
            Serialization::Archive ar{std::move(blob)};
            try {
                Common::RecoverableScope recoverable;
                if (ar.SizeBytes() < 24 || !LoadShaderMeta(ar, info, spec, perm_idx)) {
                    continue;
                }
            } catch (...) {
                continue;
            }
            const auto spv_name = fmt::format("{:#018x}_{}", info.pgm_hash, perm_idx);
            if (store.Exists(Storage::BlobType::ShaderBinary, spv_name)) {
                continue;
            }
            std::vector<u8> program;
            if (Common::FS::IOFile file{dir / fmt::format("{:016x}.bin", info.pgm_hash),
                                        Common::FS::FileAccessMode::Read};
                file.IsOpen()) {
                program.resize(file.GetSize());
                file.ReadSpan(std::span{program});
            }
            if (program.empty()) {
                ++no_program;
                continue;
            }
            std::vector<u32> spv;
            if (!ReplayTranslate(profile, pools, program, info, spec, spv)) {
                ++failed;
                continue;
            }
            RegisterShaderBinary(std::move(spv), info.pgm_hash, perm_idx);
            ++rebuilt;
        }
    };
    {
        std::vector<std::jthread> workers;
        for (u32 t = 1; t < threads; ++t) {
            workers.emplace_back([&] {
                Common::SetCurrentThreadName("shadGT:PackTranslate");
                work();
            });
        }
        work();
    }
    if (rebuilt + failed + no_program != 0) {
        LOG_WARNING(Render_Vulkan,
                    "PB-1: {} shaders translated from this PC's game files in {:.1f} s on {} "
                    "threads ({} failed, {} without their program)",
                    rebuilt.load(),
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(),
                    threads, failed.load(), no_program.load());
    }
}

// PB-2 (SHADGT_TEMPLATE_TEST=<folder>): for the programs in <folder>\unseen.txt, how many of
// their stored records have the same specialization as a record of another program (a
// "template" an unseen program could borrow), and for pipelines of two unseen programs, how far
// apart the vertex and fragment programs sit in their file (<folder>\slots.tsv: hash, path,
// slot). Results in the log.
void PipelineCache::TemplateTest(const std::string& dir) {
    Common::SetCurrentThreadName("shadGT:TemplateTest");
    std::unordered_set<u64> unseen;
    {
        std::ifstream in{std::filesystem::path{dir} / "unseen.txt"};
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty()) unseen.insert(std::stoull(line, nullptr, 16));
        }
    }
    std::unordered_map<u64, std::pair<std::string, int>> slots;
    {
        std::ifstream in{std::filesystem::path{dir} / "slots.tsv"};
        std::string h, path, slot;
        while (std::getline(in, h, '\t') && std::getline(in, path, '\t') && std::getline(in, slot)) {
            slots[std::stoull(h, nullptr, 16)] = {path, std::stoi(slot)};
        }
    }
    struct Record {
        u64 pgm;
        std::unique_ptr<Shader::Info> info;
        Shader::StageSpecialization spec;
    };
    std::vector<Record> records;
    std::unordered_map<u64, u64> perm_to_pgm;
    auto& store = Storage::DataBase::Instance();
    for (const auto& [name, time] : store.ListBlobs(Storage::BlobType::ShaderMeta)) {
        std::vector<u8> blob;
        store.Load(Storage::BlobType::ShaderMeta, name, blob);
        Record r;
        r.info = std::make_unique<Shader::Info>();
        r.spec.info = r.info.get();
        size_t perm_idx{};
        Serialization::Archive ar{std::move(blob)};
        try {
            Common::RecoverableScope recoverable;
            if (ar.SizeBytes() < 24 || !LoadShaderMeta(ar, *r.info, r.spec, perm_idx)) continue;
        } catch (...) {
            continue;
        }
        r.spec.info = r.info.get();
        r.pgm = r.info->pgm_hash;
        perm_to_pgm[std::stoull(name, nullptr, 16)] = r.pgm;
        records.push_back(std::move(r));
    }
    u64 tried = 0, matched = 0, by_stage_tried[8]{}, by_stage_matched[8]{};
    std::map<std::string, u64> reasons;
    for (const auto& p : records) {
        if (!unseen.contains(p.pgm)) continue;
        ++tried;
        const u32 stage = std::min<u32>(u32(p.info->sw_stage), 7);
        ++by_stage_tried[stage];
        bool found = false;
        const char* best_reason = "no record of that stage";
        for (const auto& t : records) {
            if (unseen.contains(t.pgm) || t.info->sw_stage != p.info->sw_stage) continue;
            if (t.spec == p.spec) {
                found = true;
                break;
            }
            u32 index{};
            if (const char* why = t.spec.FirstDifference(p.spec, index)) best_reason = why;
        }
        if (found) {
            ++matched;
            ++by_stage_matched[stage];
        } else {
            ++reasons[best_reason];
        }
    }
    std::string why_text;
    for (const auto& [why, n] : reasons) why_text += fmt::format(" {}={}", why, n);
    LOG_WARNING(Render_Vulkan,
                "PB-2 templates: {} records of unseen programs, {} have the specialization of a "
                "record of another program; by stage (same/all) fs {}/{} vs {}/{} cs {}/{}; last "
                "difference of the others:{}",
                tried, matched, by_stage_matched[0], by_stage_tried[0], by_stage_matched[3],
                by_stage_tried[3], by_stage_matched[5], by_stage_tried[5], why_text);
    // Vertex/fragment pairs of unseen programs: their distance in the file.
    std::map<int, u64> distance;
    u64 pairs = 0, other_file = 0, no_slot = 0, fs_unseen_pipelines = 0, fs_unseen_vs_known = 0;
    std::unordered_map<u64, u64> known_vs;
    for (const auto& [name, time] : store.ListBlobs(Storage::BlobType::PipelineKey)) {
        if (!name.starts_with("g_")) continue;
        std::vector<u8> blob;
        store.Load(Storage::BlobType::PipelineKey, name, blob);
        GraphicsPipelineKey key{};
        GraphicsPipeline::SerializationSupport sdata{};
        try {
            Common::RecoverableScope recoverable;
            if (!LoadStoredGraphicsPipeline(std::move(blob), key, sdata)) continue;
        } catch (...) {
            continue;
        }
        const auto vs = perm_to_pgm.find(key.stage_hashes[u32(Shader::SwStage::Vertex)]);
        const auto fs = perm_to_pgm.find(key.stage_hashes[u32(Shader::SwStage::Fragment)]);
        if (vs != perm_to_pgm.end() && fs != perm_to_pgm.end() && unseen.contains(fs->second)) {
            ++fs_unseen_pipelines;
            if (!unseen.contains(vs->second)) {
                ++fs_unseen_vs_known;
                known_vs[vs->second]++;
            }
        }
        if (vs == perm_to_pgm.end() || fs == perm_to_pgm.end() || !unseen.contains(vs->second) ||
            !unseen.contains(fs->second)) {
            continue;
        }
        ++pairs;
        const auto a = slots.find(vs->second);
        const auto b = slots.find(fs->second);
        if (a == slots.end() || b == slots.end()) {
            ++no_slot;
        } else if (a->second.first != b->second.first) {
            ++other_file;
        } else {
            ++distance[std::clamp(b->second.second - a->second.second, -9, 9)];
        }
    }
    std::string dist_text;
    for (const auto& [d, n] : distance) dist_text += fmt::format(" {}:{}", d, n);
    LOG_WARNING(Render_Vulkan,
                "PB-2 pairs: {} pipelines of two unseen programs; {} in different files, {} "
                "without a slot; fragment slot minus vertex slot (count):{}",
                pairs, other_file, no_slot, dist_text);
    // Simulation of the loading-screen rule: a pipeline of an unseen fragment program P and a
    // known vertex permutation V is predicted when a known pipeline with the same V and the same
    // state (everything but the fragment stage) has a fragment record whose specialization is
    // P's. Counts how many of the real pipelines would have been predicted, and how many
    // candidates the rule makes.
    {
        std::unordered_map<u64, const Record*> rec_by_perm;
        for (const auto& [perm, pgm] : perm_to_pgm) {
            (void)pgm;
        }
        // perm hash -> record (records are in ListBlobs order; rebuild a map from names)
        std::unordered_map<u64, size_t> perm_index;
        {
            size_t i = 0;
            for (const auto& [name, time] : store.ListBlobs(Storage::BlobType::ShaderMeta)) {
                (void)time;
                if (i < records.size()) {
                    perm_index[std::stoull(name, nullptr, 16)] = i;
                }
                ++i;
            }
        }
        struct Known {
            GraphicsPipelineKey key;
        };
        std::unordered_map<u64, std::vector<GraphicsPipelineKey>> known_by_vs;
        std::vector<GraphicsPipelineKey> wanted;
        const u32 vs_i = u32(Shader::SwStage::Vertex), fs_i = u32(Shader::SwStage::Fragment);
        for (const auto& [name, time] : store.ListBlobs(Storage::BlobType::PipelineKey)) {
            if (!name.starts_with("g_")) continue;
            std::vector<u8> blob;
            store.Load(Storage::BlobType::PipelineKey, name, blob);
            GraphicsPipelineKey key{};
            GraphicsPipeline::SerializationSupport sdata{};
            try {
                Common::RecoverableScope recoverable;
                if (!LoadStoredGraphicsPipeline(std::move(blob), key, sdata)) continue;
            } catch (...) {
                continue;
            }
            const auto vs = perm_to_pgm.find(key.stage_hashes[vs_i]);
            const auto fs = perm_to_pgm.find(key.stage_hashes[fs_i]);
            if (vs == perm_to_pgm.end() || fs == perm_to_pgm.end() || unseen.contains(vs->second)) {
                continue;
            }
            if (unseen.contains(fs->second)) {
                wanted.push_back(key);
            } else {
                known_by_vs[key.stage_hashes[vs_i]].push_back(key);
            }
        }
        u64 predicted = 0, candidates = 0;
        for (const auto& want : wanted) {
            const auto it = known_by_vs.find(want.stage_hashes[vs_i]);
            if (it == known_by_vs.end()) continue;
            const auto pi = perm_index.find(want.stage_hashes[fs_i]);
            if (pi == perm_index.end() || pi->second >= records.size()) continue;
            const auto& p_spec = records[pi->second].spec;
            bool hit = false;
            for (const auto& known : it->second) {
                GraphicsPipelineKey a = want, b = known;
                a.stage_hashes[fs_i] = 0;
                b.stage_hashes[fs_i] = 0;
                if (!(a == b)) continue;
                ++candidates;
                const auto ti = perm_index.find(known.stage_hashes[fs_i]);
                if (ti != perm_index.end() && ti->second < records.size() &&
                    records[ti->second].spec == p_spec) {
                    hit = true;
                }
            }
            predicted += hit ? 1 : 0;
        }
        LOG_WARNING(Render_Vulkan,
                    "PB-2 prediction: {} pipelines of unseen fragment and known vertex programs; "
                    "{} predicted by a known pipeline with the same vertex permutation and state "
                    "and an equal fragment specialization ({} same-state candidates in all)",
                    wanted.size(), predicted, candidates);
    }
    std::vector<std::pair<u64, u64>> top(known_vs.begin(), known_vs.end());
    std::ranges::sort(top, [](const auto& a, const auto& b) { return a.second > b.second; });
    std::string top_text;
    for (size_t i = 0; i < std::min<size_t>(top.size(), 8); ++i) {
        const auto s = slots.find(top[i].first);
        top_text += fmt::format(" {:#x}x{} ({})", top[i].first, top[i].second,
                                s != slots.end() ? s->second.first : "not in the files");
    }
    LOG_WARNING(Render_Vulkan,
                "PB-2 unseen fragment shaders: {} pipelines, {} with a vertex shader seen before "
                "({} different ones); most used:{}",
                fs_unseen_pipelines, fs_unseen_vs_known, known_vs.size(), top_text);
}

void PipelineCache::ReplayTest(const std::string& dir) {
    Common::SetCurrentThreadName("shadGT:ReplayTest");
    auto& store = Storage::DataBase::Instance();
    const auto metas = store.ListBlobs(Storage::BlobType::ShaderMeta);
    Shader::Pools pools;
    u64 tested = 0, same = 0, differ = 0, failed = 0, no_program = 0, by_stage_same[8]{}, by_stage_all[8]{};
    std::vector<std::string> identical, not_identical;
    for (const auto& [name, time] : metas) {
        std::vector<u8> blob;
        store.Load(Storage::BlobType::ShaderMeta, name, blob);
        Shader::Info info{};
        Shader::StageSpecialization spec{};
        spec.info = &info;
        size_t perm_idx{};
        Serialization::Archive ar{std::move(blob)};
        try {
            Common::RecoverableScope recoverable;
            if (ar.SizeBytes() < 24 || !LoadShaderMeta(ar, info, spec, perm_idx)) {
                continue;
            }
        } catch (...) {
            continue;
        }
        const auto path = std::filesystem::path{dir} / fmt::format("{:016x}.bin", info.pgm_hash);
        std::vector<u8> program;
        if (Common::FS::IOFile file{path, Common::FS::FileAccessMode::Read}; file.IsOpen()) {
            program.resize(file.GetSize());
            file.ReadSpan(std::span{program});
        }
        if (program.empty()) {
            ++no_program;
            not_identical.push_back(fmt::format("{}\t{:016x}", name, info.pgm_hash));
            continue;
        }
        std::vector<u32> stored_spv;
        store.Load(Storage::BlobType::ShaderBinary, fmt::format("{:#018x}_{}", info.pgm_hash, perm_idx),
                   stored_spv);
        std::vector<u32> spv;
        ++tested;
        const u32 stage = std::min<u32>(u32(info.sw_stage), 7);
        ++by_stage_all[stage];
        if (!ReplayTranslate(profile, pools, program, info, spec, spv)) {
            ++failed;
            not_identical.push_back(fmt::format("{}\t{:016x}", name, info.pgm_hash));
        } else if (spv == stored_spv) {
            ++same;
            ++by_stage_same[stage];
            identical.push_back(fmt::format("{}\t{:016x}", name, info.pgm_hash));
        } else {
            ++differ;
            not_identical.push_back(fmt::format("{}\t{:016x}", name, info.pgm_hash));
            if (differ <= 10) {
                LOG_WARNING(Render_Vulkan, "PB-1: {} differs (stage {}, {} vs {} words)", name,
                            stage, spv.size(), stored_spv.size());
            }
        }
    }
    LOG_WARNING(Render_Vulkan,
                "PB-1 replay test: {} shaders tested, {} identical, {} different, {} failed, {} "
                "without a program file; identical by stage (sw stage: same/all): {}/{} {}/{} {}/{} "
                "{}/{} {}/{} {}/{}",
                tested, same, differ, failed, no_program, by_stage_same[0], by_stage_all[0],
                by_stage_same[1], by_stage_all[1], by_stage_same[2], by_stage_all[2],
                by_stage_same[3], by_stage_all[3], by_stage_same[4], by_stage_all[4],
                by_stage_same[5], by_stage_all[5]);
    // The records that translate back exactly, for RyGT's shader pack.
    std::ofstream list{Common::FS::GetUserPath(Common::FS::PathType::LogDir) / "replay_identical.txt"};
    for (const auto& name : identical) {
        list << name << '\n';
    }
    // The others: a program is shipped only with all of its permutations (their indices are
    // the store's, and a gap made the renderer build one pipeline again and again).
    std::ofstream other{Common::FS::GetUserPath(Common::FS::PathType::LogDir) / "replay_other.txt"};
    for (const auto& name : not_identical) {
        other << name << '\n';
    }
}

// PB-4 (SHADGT_DUMP_STORE=<folder>): writes the store's shader records and pipeline keys as
// text, for research on predicting them from the game's files: <folder>\metas.tsv (each record
// translated again from <folder>\programs\<hash>.bin, with every resource's sharp read from the
// record's user data) and <folder>\keys.tsv.
void PipelineCache::DumpStore(const std::string& dir) {
    Common::SetCurrentThreadName("shadGT:DumpStore");
    const auto hex = [](const void* data, size_t size) {
        std::string out;
        const auto* bytes = static_cast<const u8*>(data);
        for (size_t i = 0; i < size; ++i) {
            out += fmt::format("{:02x}", bytes[i]);
        }
        return out;
    };
    auto& store = Storage::DataBase::Instance();
    Shader::Pools pools;
    u64 written = 0, no_program = 0, failed = 0;
    {
        std::ofstream out{std::filesystem::path{dir} / "metas.tsv"};
        out << "name\tpgm\tperm\tstage\tflat_dw\truntime\tvs_attribs\tfetch\tbuffers\timages\tsamplers"
               "\tspec_buffers\tspec_images\tspec_samplers\n";
        for (const auto& [name, time] : store.ListBlobs(Storage::BlobType::ShaderMeta)) {
            std::vector<u8> blob;
            store.Load(Storage::BlobType::ShaderMeta, name, blob);
            Shader::Info stored{};
            Shader::StageSpecialization spec{};
            spec.info = &stored;
            size_t perm_idx{};
            Serialization::Archive ar{std::move(blob)};
            try {
                Common::RecoverableScope recoverable;
                if (ar.SizeBytes() < 24 || !LoadShaderMeta(ar, stored, spec, perm_idx)) continue;
            } catch (...) {
                continue;
            }
            std::string runtime;
            const auto& rt = spec.runtime_info;
            if (stored.sw_stage == Shader::SwStage::Fragment) {
                const auto& fs = rt.hw.fs;
                runtime = fmt::format("fs en={} addr={} inputs={} [",
                                      hex(&fs.en_flags, sizeof(fs.en_flags)),
                                      hex(&fs.addr_flags, sizeof(fs.addr_flags)), fs.num_inputs);
                for (u32 i = 0; i < fs.num_inputs && i < fs.inputs.size(); ++i) {
                    const auto& in = fs.inputs[i];
                    runtime += fmt::format("{}{}{}{},", in.param_index, in.is_default ? "d" : "",
                                           in.is_flat ? "f" : "", in.is_default ? in.default_value : 0);
                }
                runtime += "] cb=[";
                for (const auto& cb : fs.color_buffers) {
                    runtime += fmt::format("{}/{}/{}/{}/{},", u32(cb.data_format), u32(cb.num_format),
                                           u32(cb.num_conversion), u32(cb.export_format),
                                           hex(&cb.swizzle, sizeof(cb.swizzle)));
                }
                runtime += fmt::format("] z={} samples={} mrtz={} dual={}", u32(fs.z_export_format),
                                       fs.num_samples, fs.mrtz_mask, fs.dual_source_blending);
            } else if (stored.hw_stage == Shader::HwStage::Vertex) {
                const auto& vs = rt.hw.vs;
                runtime = fmt::format("vs outputs={} map={} clip_disable={} ucp={}", vs.num_outputs,
                                      hex(vs.outputs.data(), sizeof(vs.outputs)), vs.clip_disable,
                                      vs.user_clip_plane_mask);
            } else {
                runtime = fmt::format("stage{} {}", u32(stored.hw_stage), hex(&rt, sizeof(rt)));
            }
            runtime += fmt::format(" ud={} vgprs={}/{}", rt.props.num_user_data,
                                   rt.props.num_input_vgprs, rt.props.num_allocated_vgprs);
            std::string vs_attribs;
            for (const auto& a : spec.vs_attribs) {
                vs_attribs += fmt::format("{}/{}/{},", a.divisor, u32(a.num_class),
                                          hex(&a.dst_select, sizeof(a.dst_select)));
            }
            std::string fetch;
            for (const auto& a : spec.fetch_shader_data.attributes) {
                fetch += hex(&a, sizeof(a)) + ",";
            }
            std::string spec_buffers, spec_images, spec_samplers;
            for (const auto& b : spec.buffers) {
                spec_buffers += fmt::format("{}/{}/{}/{}/{},", u32(b.stride), u32(b.is_formatted),
                                            u32(b.data_format), u32(b.num_format),
                                            u32(b.swizzle_enable));
            }
            for (const auto& i : spec.images) {
                spec_images += fmt::format("{}/{}/{}/{}/{}/{},", u32(i.type), i.is_integer,
                                           i.is_storage, i.is_srgb, u32(i.num_conversion),
                                           i.num_bindings);
            }
            for (const auto& s : spec.samplers) {
                spec_samplers += fmt::format("{}/{},", u32(s.force_unnormalized), u32(s.force_degamma));
            }
            std::string buffers = "-", images = "-", samplers = "-";
            std::vector<u8> program;
            if (Common::FS::IOFile file{std::filesystem::path{dir} / "programs" /
                                            fmt::format("{:016x}.bin", stored.pgm_hash),
                                        Common::FS::FileAccessMode::Read};
                file.IsOpen()) {
                program.resize(file.GetSize());
                file.ReadSpan(std::span{program});
            }
            if (program.empty()) {
                ++no_program;
            } else {
                std::vector<u32> spv;
                const bool ok = ReplayTranslate(
                    profile, pools, program, stored, spec, spv, [&](const Shader::Info& info) {
                        buffers.clear();
                        images.clear();
                        samplers.clear();
                        for (const auto& b : info.buffers) {
                            const auto sharp = b.GetSharp(info);
                            buffers += fmt::format("{}/{}/{}/{}:{},", u32(b.buffer_type), b.is_written,
                                                   b.is_formatted, u32(b.used_types),
                                                   hex(&sharp, sizeof(sharp)));
                        }
                        for (const auto& i : info.images) {
                            const auto sharp = i.GetSharp(info);
                            images += fmt::format("{}{}{}{}:{},", i.is_depth ? "d" : "",
                                                  i.is_array ? "a" : "", i.is_written ? "w" : "",
                                                  i.is_r128 ? "r" : "", hex(&sharp, sizeof(sharp)));
                        }
                        for (const auto& s : info.samplers) {
                            const auto sharp = s.GetSharp(info);
                            samplers += hex(&sharp, sizeof(sharp)) + ",";
                        }
                    });
                if (!ok) {
                    ++failed;
                }
            }
            out << name << '\t' << fmt::format("{:016x}", stored.pgm_hash) << '\t' << perm_idx << '\t'
                << u32(stored.sw_stage) << '\t' << stored.flattened_ud_buf.size() << '\t' << runtime
                << '\t' << vs_attribs << '\t' << fetch << '\t' << buffers << '\t' << images << '\t'
                << samplers << '\t' << spec_buffers << '\t' << spec_images << '\t' << spec_samplers
                << '\n';
            ++written;
        }
    }
    u64 keys = 0;
    {
        std::ofstream out{std::filesystem::path{dir} / "keys.tsv"};
        out << "name\tstages\tvertex_formats\tcolor\tblend\twrite_masks\tmisc\n";
        for (const auto& [name, time] : store.ListBlobs(Storage::BlobType::PipelineKey)) {
            if (!name.starts_with("g_")) continue;
            std::vector<u8> blob;
            store.Load(Storage::BlobType::PipelineKey, name, blob);
            GraphicsPipelineKey key{};
            GraphicsPipeline::SerializationSupport sdata{};
            try {
                Common::RecoverableScope recoverable;
                if (!LoadStoredGraphicsPipeline(std::move(blob), key, sdata)) continue;
            } catch (...) {
                continue;
            }
            std::string stages, formats, color, blend, masks;
            for (const auto h : key.stage_hashes) stages += fmt::format("{:x},", h);
            for (const auto f : key.vertex_buffer_formats) {
                if (f != vk::Format::eUndefined) formats += fmt::format("{},", u32(f));
            }
            for (u32 i = 0; i < key.num_color_attachments && i < key.color_buffers.size(); ++i) {
                const auto& cb = key.color_buffers[i];
                color += fmt::format("{}/{}/{}/{},", u32(cb.data_format), u32(cb.num_format),
                                     u32(cb.num_conversion), u32(cb.export_format));
                blend += hex(&key.blend_controls[i], sizeof(key.blend_controls[i])) + ",";
                masks += fmt::format("{},", u32(key.write_masks[i]));
            }
            out << name << '\t' << stages << '\t' << formats << '\t' << color << '\t' << blend << '\t'
                << masks << '\t'
                << fmt::format("cbmask={} samples={}/{} mrt={:x} z={} stencil={} prim={} poly={} "
                               "patch={}",
                               hex(&key.cb_shader_mask, sizeof(key.cb_shader_mask)),
                               key.num_samples, key.depth_samples, key.mrt_mask, u32(key.z_format),
                               u32(key.stencil_format), u32(key.prim_type), u32(key.polygon_mode),
                               key.patch_control_points)
                << '\n';
            ++keys;
        }
    }
    LOG_WARNING(Render_Vulkan,
                "PB-4 store dump: {} shader records ({} without a program, {} failed), {} pipeline "
                "keys in {}",
                written, no_program, failed, keys, dir);
}

} // namespace Vulkan
