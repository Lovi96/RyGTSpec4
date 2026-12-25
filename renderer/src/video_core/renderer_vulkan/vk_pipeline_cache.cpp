#include "video_core/renderer_vulkan/vk_pipeline_cache_internal.h"

namespace Vulkan {
#ifndef NDEBUG
ReadAheadKeyTrace* PipelineCache::KeyTrace() noexcept {
    if (!read_ahead_key_trace_initialized) {
        read_ahead_key_trace_initialized = true;
        if (KeyTraceEnabled())
            read_ahead_key_trace.reset(new (std::nothrow) ReadAheadKeyTrace);
    }
    return read_ahead_key_trace.get();
}
void PipelineCache::TraceRecorderSelected(const GraphicsPipeline& pipeline,
                                          const DrawIndirectParams& params) noexcept {
    if (!KeyTraceEnabled()) return;
    try {
    std::unique_lock lock{lookup_mutex, std::try_to_lock};
    if (!lock.owns_lock()) { ++read_ahead_key_trace_dropped; return; }
    if (auto* trace = KeyTrace())
        trace->RecorderSelected(pipeline.GetGraphicsKey(), KeyTracePrograms(pipeline.GetStages()),
                                params.is_indirect, params.tessellate_quads,
                                AmdGpu::ReadAheadPair::recorder ? AmdGpu::ReadAheadPair::current : 0);
    else ++read_ahead_key_trace_dropped;
    } catch (...) { ++read_ahead_key_trace_dropped; }
}
void PipelineCache::ReportKeyTrace() noexcept {
    try {
        auto* trace = KeyTrace();
        if (!trace) return;
        const auto s = trace->Take();
        const auto dropped = read_ahead_key_trace_dropped.exchange(0);
        if (!s.ahead && !s.actual_observations && !s.recorder_selected && !dropped &&
            !s.dequeued_decoded && !s.dequeued_scan) return;
        std::string fields, stages;
        for (size_t i = 0; i < s.fields.size(); ++i)
            fields += fmt::format(" {}={}", ReadAheadKeyTrace::FieldNames[i], s.fields[i]);
        for (size_t i = 0; i < s.stage_mismatch.size(); ++i)
            stages += fmt::format(" {}={}", i, s.stage_mismatch[i]);
        LOG_WARNING(Render_Vulkan, "AHEAD-KEY-TRACE bounded interval: ahead={} actual_hook_observations={} retained_ahead_first_demand={} evicted_undemanded={} evicted_demanded={}; first_diff:{}; no_same_stages_vs_latest:{}",
                    s.ahead, s.actual_observations, s.exact_later, s.evicted_undemanded, s.evicted_demanded, fields, stages);
        LOG_WARNING(Render_Vulkan, "AHEAD-KEY-TRACE recorder_selected={} retained_first_selected={} evicted_unselected={} evicted_selected={} dropped_lock={} same_program_same_stage={} same_program_different_stage={} no_retained_program_match={} ahead_evaluation_params_direct/indirect/tess={}/{}/{} params_selected_direct/indirect/tess={}/{}/{}",
                    s.recorder_selected, s.selected_first, s.evicted_unselected, s.evicted_selected, dropped, s.same_program_same_stages,
                    s.same_program_different_stages, s.no_program_match, s.ahead_params[0], s.ahead_params[1],
                    s.ahead_params[2], s.selected_params[0], s.selected_params[1], s.selected_params[2]);
        LOG_WARNING(Render_Vulkan, "AHEAD-PAIR-TRACE dequeued_decoded={} dequeued_scan={} decoded_indirect={} at_or_before_recorder_started_highwater={} paired_prediction_first={} paired_selection_first={} pair_evicted_unmatched={} pair_evicted_prediction_only={} pair_evicted_selection_only={} key_equal={} key_different={} program_equal={} program_different={} stage_mismatch={}/{}/{}/{}/{}",
                    s.dequeued_decoded, s.dequeued_scan, s.decoded_indirect, s.at_or_before_recorder_started_highwater,
                    s.paired_prediction_first, s.paired_selection_first, s.pair_evicted_unmatched,
                    s.pair_evicted_prediction_only, s.pair_evicted_selection_only,
                    s.pair_key_equal, s.pair_key_different, s.pair_program_equal, s.pair_program_different,
                    s.pair_stage_mismatch[0], s.pair_stage_mismatch[1], s.pair_stage_mismatch[2],
                    s.pair_stage_mismatch[3], s.pair_stage_mismatch[4]);
        for (size_t i = 0; i < s.pair_example_count; ++i) {
            const auto& p = s.pair_examples[i];
            LOG_WARNING(Render_Vulkan, "AHEAD-PAIR-TRACE example token={} prediction_first={} predicted_key={:#x} selected_key={:#x} predicted_stages={:#x}/{:#x}/{:#x}/{:#x}/{:#x} selected_stages={:#x}/{:#x}/{:#x}/{:#x}/{:#x} predicted_programs={:#x}/{:#x}/{:#x}/{:#x}/{:#x} selected_programs={:#x}/{:#x}/{:#x}/{:#x}/{:#x}",
                p.token, p.prediction_first, std::hash<GraphicsPipelineKey>{}(p.predicted), std::hash<GraphicsPipelineKey>{}(p.selected),
                p.predicted.stage_hashes[0], p.predicted.stage_hashes[1], p.predicted.stage_hashes[2], p.predicted.stage_hashes[3], p.predicted.stage_hashes[4],
                p.selected.stage_hashes[0], p.selected.stage_hashes[1], p.selected.stage_hashes[2], p.selected.stage_hashes[3], p.selected.stage_hashes[4],
                p.predicted_programs[0], p.predicted_programs[1], p.predicted_programs[2], p.predicted_programs[3], p.predicted_programs[4],
                p.selected_programs[0], p.selected_programs[1], p.selected_programs[2], p.selected_programs[3], p.selected_programs[4]);
        }
        for (size_t i = 0; i < s.example_count; ++i) {
            const auto& e = s.examples[i];
            LOG_WARNING(Render_Vulkan, "AHEAD-KEY-TRACE example same_programs={} first_diff={} ahead_key={:#x} selected_key={:#x} ahead_stages={:#x}/{:#x}/{:#x}/{:#x}/{:#x} selected_stages={:#x}/{:#x}/{:#x}/{:#x}/{:#x} ahead_programs={:#x}/{:#x}/{:#x}/{:#x}/{:#x} selected_programs={:#x}/{:#x}/{:#x}/{:#x}/{:#x}",
                        e.same_programs, ReadAheadKeyTrace::FieldNames[e.field], std::hash<GraphicsPipelineKey>{}(e.ahead),
                        std::hash<GraphicsPipelineKey>{}(e.actual), e.ahead.stage_hashes[0],
                        e.ahead.stage_hashes[1], e.ahead.stage_hashes[2], e.ahead.stage_hashes[3], e.ahead.stage_hashes[4],
                        e.actual.stage_hashes[0], e.actual.stage_hashes[1], e.actual.stage_hashes[2], e.actual.stage_hashes[3], e.actual.stage_hashes[4],
                        e.ahead_programs[0], e.ahead_programs[1], e.ahead_programs[2], e.ahead_programs[3], e.ahead_programs[4],
                        e.actual_programs[0], e.actual_programs[1], e.actual_programs[2], e.actual_programs[3], e.actual_programs[4]);
        }
    } catch (...) { /* Diagnostics cannot affect rendering. */ }
}
#endif

u32* DiagLdsReadCounters() {
    return g_lds_read_counters.load(std::memory_order_acquire);
}
bool SaveDriverCacheAtExit() {
    Shader::DirectLearning::Save(); // PERF-GTS-479: what this run read in place
    return ExitCacheRegistry().Invoke([](PipelineCache& cache) { cache.PersistDriverCacheForExit(); });
}
// PERF-SGT-017 (SHADGT_PIPELINE_OWNER_BATCH=0: as before): the recorder gave each spliced list's
// pipeline keep-alives to the cleanup worker on their own, 1,670 times a second in a GT7 race: a
// std::function allocation, the queue's lock and a wake system call each time (Nsight Systems:
// ZwAlertThreadByThreadId under PipelineCleanupWorker::Enqueue), only for the worker to drop the
// references. They are collected here and handed over 512 at a time or after 100 ms; a keep-alive
// held a little longer changes nothing. Flushed before the worker is drained at shutdown.



bool CompilationInProgress() {
    return PipelineBuildsRunning() != 0 ||
           g_shader_translations_running.load(std::memory_order_relaxed) != 0;
}

// PERF-310: in a race, shader translations and pipeline builds run below the game's priority.
// On CPUs without efficiency cores PERF-097 keeps nothing apart: a burst of new shaders on a
// 6-core Ryzen took 3-4 threads from GT Sport's 12 job threads and the recorder, and the race
// fell from 30 to 12-17 fps until it was done. Draws are skipped while their pipeline builds
// (PERF-076), so the compiles only take longer. SHADGT_COMPILE_PRIORITY=normal keeps them level.
static bool CompileBelowGame() {
#ifdef RYTY_GPU
    static const bool enabled = [] {
        const char* env = std::getenv("SHADGT_COMPILE_PRIORITY");
        return !(env && std::string_view{env} == "normal");
    }();
    return enabled && RytyGtsInRace();
#else
    return false;
#endif
}

extern "C" __declspec(dllexport) int RytyTestTessLayoutKeys() {
    unsigned cases=0;
    for (u32 stride : {0u, 24u, 128u, 160u, 65536u}) {
        Shader::StageSpecialization key{};
        Shader::RuntimeInfo compiled{};
        compiled.Initialize(Shader::HwStage::Vertex, Shader::SwStage::TessellationEval);
        compiled.sw.tes.hs_output_cp_stride=stride;
        key.runtime_info=compiled;
        key.runtime_info.sw.tes.hs_output_cp_stride=0x3f800000;
        KeepCompiledTessellationLayout(key,compiled);
        if(key.runtime_info.sw.tes.hs_output_cp_stride!=stride)return -1;
        ++cases;
        compiled.Initialize(Shader::HwStage::Hull, Shader::SwStage::TessellationControl);
        compiled.sw.tcs.hs_output_cp_stride=stride;
        compiled.sw.tcs.ls_stride=24;
        compiled.sw.tcs.hs_output_base=0x700;
        key.runtime_info=compiled;
        key.runtime_info.sw.tcs.hs_output_cp_stride=0xbf800000;
        key.runtime_info.sw.tcs.ls_stride=0x3f800000;
        key.runtime_info.sw.tcs.hs_output_base=0x3f800000;
        key.runtime_info.sw.tcs.num_threads=4;
        KeepCompiledTessellationLayout(key,compiled);
        if(key.runtime_info.sw.tcs.hs_output_cp_stride!=stride || key.runtime_info.sw.tcs.ls_stride!=24 || key.runtime_info.sw.tcs.hs_output_base!=0x700 || key.runtime_info.sw.tcs.num_threads!=4)return -2;
        ++cases;
    }
    Shader::StageSpecialization key{};Shader::RuntimeInfo compiled{};
    compiled.Initialize(Shader::HwStage::Vertex,Shader::SwStage::Vertex);
    key.runtime_info=compiled;key.runtime_info.sw.vs.step_rate_0=19;
    KeepCompiledTessellationLayout(key,compiled);
    if(key.runtime_info.sw.vs.step_rate_0!=19)return -3;
    return cases+1;
}
static_assert(std::is_trivially_copyable_v<Shader::RuntimeInfo>);
static_assert(std::is_trivially_copyable_v<Shader::Backend::Bindings>);
static_assert(std::is_trivially_copyable_v<Shader::Info::PinnedFetchSharp>);
static_assert(std::is_trivially_copyable_v<Shader::Gcn::VertexAttribute>);

extern "C" __declspec(dllexport) int RytyTestOwnedTranslationInputs() {
    unsigned cases{};
    for (auto stage : {Shader::SwStage::TessellationControl, Shader::SwStage::TessellationEval}) {
        for (u32 stride : {24u, 128u, 160u, 65536u}) {
            Shader::Info info{};
            info.sw_stage = stage;
            Shader::RuntimeInfo runtime{};
            runtime.Initialize(stage == Shader::SwStage::TessellationControl ? Shader::HwStage::Hull
                                                                           : Shader::HwStage::Vertex,
                               stage);
            auto owned = std::make_shared<OwnedTranslation>(runtime);
            if (stage == Shader::SwStage::TessellationControl) {
                owned->compiled_runtime.sw.tcs.ls_stride = 24;
                owned->compiled_runtime.sw.tcs.hs_output_cp_stride = stride;
                owned->compiled_runtime.sw.tcs.hs_output_base = 0x700;
            } else {
                owned->compiled_runtime.sw.tes.hs_output_cp_stride = stride;
            }
            // A default Info has no usable tessellation V# or user-data table.
            // Construction must consume the owned layout without accessing either.
            Shader::Profile profile{};
            bool passed{};
            std::thread worker([owned, &info, &profile, runtime, stage, stride, &passed] {
                Shader::StageSpecialization key(info, runtime, profile, {}, nullptr,
                                                &owned->compiled_runtime);
                passed = stage == Shader::SwStage::TessellationControl
                    ? key.runtime_info.sw.tcs.hs_output_cp_stride == stride &&
                      key.runtime_info.sw.tcs.ls_stride == 24 && key.runtime_info.sw.tcs.hs_output_base == 0x700
                    : key.runtime_info.sw.tes.hs_output_cp_stride == stride;
            });
            worker.join();
            if (!passed) return -1;
            ++cases;
        }
    }
    return cases;
}
static std::atomic<bool> g_precompile_reading{};
bool PrecompileHoldsGame() {
    return g_precompile_hold.load(std::memory_order_relaxed);
}


PrecompileProgress GetPretranslateProgress() {
    const u64 total = g_pretranslate_total.load(std::memory_order_relaxed);
    const u64 done = std::min(total, g_pretranslate_done.load(std::memory_order_relaxed));
    return {total, done, g_pretranslate_active.load(std::memory_order_relaxed)};
}

PrecompileProgress GetComputeAheadProgress() {
    const u64 total = g_compute_ahead_total.load(std::memory_order_relaxed);
    const u64 done = std::min(total, g_compute_ahead_done.load(std::memory_order_relaxed));
    return {total, done, g_compute_ahead_active.load(std::memory_order_relaxed)};
}
const char* GetPrecompileReason() {
    return g_precompile_reason.load(std::memory_order_relaxed);
}
PrecompileProgress GetPrecompileProgress() {
    const u64 total = g_precompile_total.load(std::memory_order_relaxed);
    const u64 done = std::min(total, g_precompile_done.load(std::memory_order_relaxed));
    return {total, done, total != 0 && done < total};
}

}
