// REFACTOR-SGT-308: private to the vk_pipeline_cache*.cpp files. The includes and the
// file-local helpers those files share, moved here from vk_pipeline_cache.cpp; what was in
// an anonymous namespace there is in PipelineCacheShared, and its functions and variables are
// inline so every file uses one instance of each.
#pragma once

#include "video_core/renderer_vulkan/depth_min_offset.h"
#include "video_core/renderer_vulkan/shared_pipeline_policy.h"
#include "common/geometry_trace.h"
#include "video_core/renderer_vulkan/oneshot_shader.h"
#include "video_core/renderer_vulkan/shader_capture.h"
#include "video_core/renderer_vulkan/ordered_parallel_read.h"
#include "video_core/renderer_vulkan/bounded_read_cache.h"
#include "video_core/renderer_vulkan/driver_cache_snapshot.h"
#include "video_core/renderer_vulkan/pipeline_retention_budget.h"
#include "video_core/renderer_vulkan/pipeline_cleanup_worker.h"
#include "video_core/renderer_vulkan/draw_preparation_options.h"
#include "video_core/renderer_vulkan/compile_cpu_batch.h"
#include "video_core/renderer_vulkan/compute_ahead.h"
#include "video_core/renderer_vulkan/stale_pipeline_builds.h"
#include "video_core/renderer_vulkan/stored_no_pixel.h"
#include "video_core/renderer_vulkan/stored_pipeline_slack.h"
#include "video_core/renderer_vulkan/skipped_picture_read.h"
#include "video_core/renderer_vulkan/read_ahead_budget.h"
#include "video_core/renderer_vulkan/speculative_key.h"
#include "shader_recompiler/direct_learning.h"
#include "shader_recompiler/lane_read_policy.h"
#include "common/perf_monitor.h"
#include "ryty_gpu/native/poll_stride.h"
// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <map>
#include <algorithm>
#include <atomic>
#include <array>
#include <new>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <future>
#include <mutex>
#include <ranges>
#include <sstream>
#include <stdexcept>
#include <chrono>
#include <cstdlib>
#include <cwchar>
#ifndef _WIN32
extern char** environ; // FIX-SGT-255
#endif
#include "video_core/renderer_vulkan/tess_lds_scratch.h"
#include <thread>
#include <string>
#include <unordered_map>
#include <unordered_set>
#ifdef _WIN32
#include <windows.h>
#endif

#include "common/diagnostics.h"
#include "common/elf_info.h"
#include "common/guest_clock.h"
#include "common/nvtx.h"
#include "common/hash.h"
#include "common/io_file.h"
#include "common/path_util.h"
#include "common/perf_monitor.h"
#include "common/recoverable.h"
#ifdef RYTY_GPU
#include "ryty_gpu/native/menu_compile_policy.h"
#include "ryty_gpu/ryty_hdr_ui.h"
#include "ryty_gpu/ryty_ghost.h"
#include "video_core/renderer_vulkan/vk_rasterizer_native.h"
#endif
#include "common/read_capture.h"
#include "common/scope_exit.h"
#include "video_core/title_defaults.h"
#include "common/singleton.h"
#include "common/thread.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/libraries/kernel/process.h"
#include "core/memory.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/info.h"
#ifndef NDEBUG
#include "shader_recompiler/srt_arena_trace.h"
#include "video_core/renderer_vulkan/read_ahead_key_trace.h"
#endif
#include "shader_recompiler/frontend/decode.h"
#include "shader_recompiler/recompiler.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/buffer_cache/direct_memory.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/cache_storage.h"
#include "video_core/renderer_vulkan/build_queue.h"
#include "common/read_capture.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "video_core/renderer_vulkan/compile_pack.h"
#include "video_core/renderer_vulkan/compile_pack_pipeline.h"
#include "video_core/renderer_vulkan/shader_object_cache.h"
#include "video_core/renderer_vulkan/compiler_worker_budget.h"
#include "video_core/renderer_vulkan/pretranslate_crew.h"
#include "video_core/renderer_vulkan/translation_priority.h"
#include "video_core/renderer_vulkan/translation_retry.h"
#include "video_core/renderer_vulkan/single_sample_barycentric.h"
#include "video_core/renderer_vulkan/translation_job_match.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/spirv_check.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_binary_store.h" // FIX-SGT-192
#include "video_core/renderer_vulkan/pipeline_use_counts.h"     // FIX-SGT-192
#include "video_core/renderer_vulkan/vk_pipeline_serialization.h"
#include "video_core/renderer_vulkan/shader_usage_serde.h"
#include "video_core/renderer_vulkan/required_pipeline_wait.h"
#include "video_core/renderer_vulkan/one_off_regs.h"
#include "video_core/renderer_vulkan/retry_input_policy.h"
#include "video_core/renderer_vulkan/read_ahead_retry_inputs.h"
#include "video_core/renderer_vulkan/exit_save_registry.h"
#include "video_core/renderer_vulkan/compute_warm_recipe.h"
#include "video_core/renderer_vulkan/shader_store_readers.h"
#include "video_core/shader_store_policy.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "ryty_gpu/ryty_diag.h"

inline namespace PipelineCacheShared {
// FIX-SGT-094: SHADGT_SRT_FULL_MEMO=0 translates a shader whose walker the SRT walker storage
// refused again at each of its draws, as before (each try a front end on the command thread, the
// draw skipped all the same).
inline bool WalkerMemoEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("SHADGT_SRT_FULL_MEMO");
        return !(env && env[0] == '0');
    }();
    return enabled;
}
#ifdef SHADGT_DIAGNOSTICS
// FIX-SGT-094 (diagnostics builds): the draws whose pipeline lookup found no key, and the time
// those lookups took on their thread, given in the walker storage's 5 s summary. Lookups hold the
// lookup lock (PERF-047), one at a time. PERF-SGT-366: timed with the TSC, every lookup starts the
// timer and a clock read there left the module for Wine (1.3 % of the command thread in a GT7
// replay); the summary converts the ticks with the clock's time since the last summary.
struct NullDraws {
    u64 count{};
    u64 ticks{};
    std::chrono::steady_clock::time_point since{std::chrono::steady_clock::now()};
    u64 since_ticks{Common::PhaseTimer::ReadTsc()};

    /// The lookups' time in milliseconds.
    double LookupMs(std::chrono::steady_clock::time_point now) const {
        const double ms = std::chrono::duration<double, std::milli>(now - since).count();
        const u64 elapsed = Common::PhaseTimer::ReadTsc() - since_ticks;
        return ms > 0 && elapsed > 0 ? double(ticks) * ms / double(elapsed) : 0.0;
    }
};
inline NullDraws g_null_draws;
inline void NoteNullDraw(u64 lookup_start) {
    ++g_null_draws.count;
    g_null_draws.ticks += Common::PhaseTimer::ReadTsc() - lookup_start;
}
#endif

// DIAG-SGT-024 (diagnostics builds): how program searches are decided, by stage group (pixel,
// other graphics, compute), logged every 5 s: the memo's replays, the last match's packed and
// full checks, the loop over permutations and the specializations it builds.
enum SearchCount : unsigned {
    SearchCalls, SearchAhead, SearchMemo, SearchLastTried, SearchLastPacked, SearchLastSpec,
    SearchLoop, SearchLoopSpecs, SearchLoopMatched, SearchNone, SearchCountKinds,
};
#ifdef SHADGT_DIAGNOSTICS
inline std::array<std::array<std::atomic<u64>, SearchCountKinds>, 3> g_search_counts{};
inline std::atomic<long long> g_search_report{0};
inline void NoteSearch(Shader::HwStage hw_stage, SearchCount what) {
    const size_t group = hw_stage == Shader::HwStage::Fragment ? 0
                         : hw_stage == Shader::HwStage::Compute ? 2 : 1;
    g_search_counts[group][what].fetch_add(1, std::memory_order_relaxed);
    if (what != SearchCalls) return;
    // PERF-SGT-366: one search in a stride looks at the clock for the 5 s line (PERF-SGT-337); a
    // read at each one left the module for Wine, 3 % of the command thread in a GT7 replay.
    static thread_local Native::PollStride poll{Native::DefaultClockPollDraws};
    if (!poll.Due()) return;
    const long long now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    long long last = g_search_report.load(std::memory_order_relaxed);
    if (last == 0) {
        g_search_report.compare_exchange_strong(last, now);
        return;
    }
    if (now - last < 5 || !g_search_report.compare_exchange_strong(last, now)) return;
    static constexpr std::array<const char*, 3> group_names{"pixel", "other graphics", "compute"};
    std::string text;
    for (size_t g = 0; g < 3; ++g) {
        std::array<u64, SearchCountKinds> c{};
        for (size_t k = 0; k < SearchCountKinds; ++k) c[k] = g_search_counts[g][k].exchange(0);
        if (c[SearchCalls] == 0) continue;
        text += fmt::format(" {}: {} searches ({} read-ahead), memo {}, last match tried {} "
                            "(packed {}, full {}), loop {} ({} specializations built, {} matched), "
                            "none {};",
                            group_names[g], c[SearchCalls], c[SearchAhead], c[SearchMemo],
                            c[SearchLastTried], c[SearchLastPacked], c[SearchLastSpec],
                            c[SearchLoop], c[SearchLoopSpecs], c[SearchLoopMatched],
                            c[SearchNone]);
    }
    LOG_INFO(Render_Vulkan, "DIAG-SGT-024 program searches in {} s:{}", now - last, text);
}
#else
inline void NoteSearch(Shader::HwStage, SearchCount) {}
#endif
} // namespace

namespace Shader::Optimization {
extern thread_local std::span<const u32> g_diag_compiling_code;
extern thread_local u64 g_diag_compiling_hash;
} // namespace Shader::Optimization

namespace Vulkan {

#ifndef NDEBUG
// Used under the pipeline lookup lock. The allocation and all tracing are opt-in.
inline bool KeyTraceEnabled() noexcept {
    static const bool enabled = [] {
        const char* value = std::getenv("SHADGT_READ_AHEAD_KEY_TRACE");
        return value && value[0] == '1' && value[1] == '\0';
    }();
    return enabled;
}
template<class Stages>
std::array<u64, MaxShaderStages> KeyTracePrograms(const Stages& stages) {
    std::array<u64, MaxShaderStages> programs{};
    for (size_t i = 0; i < programs.size() && i < stages.size(); ++i)
        if (stages[i]) programs[i] = stages[i]->pgm_hash;
    return programs;
}
#endif

// DIAG-GTS-459 (SHADGT_DIAG_LDS_READS=1): 64 slots of two u32 counters in host-visible memory
// with a device address; hull shaders with LDS emulation add their reads to them, and the
// native report prints them. Allocated once and never freed (diagnosis only).
inline std::atomic<u32*> g_lds_read_counters{};

inline namespace PipelineCacheShared {

inline ExitSaveRegistry<PipelineCache>& ExitCacheRegistry() {
    static auto* registry = new ExitSaveRegistry<PipelineCache>();
    return *registry;
}
} // namespace PipelineCacheShared

inline PipelineCleanupWorker& PipelineRetirementWorker() {
    static PipelineCleanupWorker worker([] {
        Common::SetCurrentThreadName("shadGT:PipelineCleanup");
#ifdef _WIN32
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        SetThreadPriorityBoost(GetCurrentThread(), TRUE);
#endif
    });
    return worker;
}
inline namespace PipelineCacheShared {

struct CompletedOwnerBatch {
    std::mutex mutex;
    std::vector<std::shared_ptr<const void>> owners;
    std::chrono::steady_clock::time_point since{};
};
inline CompletedOwnerBatch& CompletedOwners() {
    static CompletedOwnerBatch batch;
    return batch;
}
inline void FlushCompletedPipelineOwners() {
    std::vector<std::shared_ptr<const void>> owners;
    {
        auto& batch = CompletedOwners();
        std::scoped_lock lock{batch.mutex};
        owners.swap(batch.owners);
    }
    if (!owners.empty()) PipelineRetirementWorker().Enqueue([owners = std::move(owners)] {});
}
inline std::atomic<u32> g_shader_translations_running{};
struct TranslationActivity {
    TranslationActivity() { g_shader_translations_running.fetch_add(1, std::memory_order_relaxed); }
    ~TranslationActivity() { g_shader_translations_running.fetch_sub(1, std::memory_order_relaxed); }
    TranslationActivity(const TranslationActivity&) = delete;
    TranslationActivity& operator=(const TranslationActivity&) = delete;
};
} // namespace PipelineCacheShared


#ifdef RYTY_GPU
bool RytyGtsInRace(); // FIX-110, ryty_game_patch.cpp
bool RytyRaceRunning();     // GAME-006, ryty_game_patch.cpp
bool RytyRaceStartSignal(); // GAME-006
bool RytyPrepareTourBusy(); // FEAT-SGT-385, ryty_game_patch.cpp
bool RytyReplayPlaying();   // FIX-GTS-531, ryty_game_patch.cpp
bool RytyGtsProjectHooks(); // FIX-GT7-140
bool RytyGtsMenuCaptureCanContinue();
bool RytyGtsMenuCaptureAvailable();
bool RytyGtsPhotoCaptureRunning(); // FIX-SGT-049
#endif

inline void ReportShaderAllocationFailure(Shader::HwStage stage, u64 hash, VAddr base,
                                           size_t words, const char* phase) {
    static thread_local u64 failures = 0;
    if (++failures > 3 && !std::has_single_bit(failures)) {
        return;
    }
    u64 available_commit = 0;
#ifdef _WIN32
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    if (GlobalMemoryStatusEx(&memory)) {
        available_commit = memory.ullAvailPageFile;
    }
#endif
    LOG_ERROR(Render_Vulkan,
              "SHADER-ALLOCATION-FAIL: {} shader {:#x} at {:#x}, {} dwords, phase {}, "
              "decoded instruction size {} bytes, available commit {} MB; draw can retry later",
              stage, hash, base, words, phase, sizeof(Shader::Gcn::GcnInst), available_commit >> 20);
}

// The key for a new module must describe the bytes translation actually used.
// Looking up an existing module still reads the current draw's constants normally.
inline void KeepCompiledTessellationLayout(Shader::StageSpecialization& spec,
                                           const Shader::RuntimeInfo& compiled) {
    if (compiled.sw_stage == Shader::SwStage::TessellationEval) {
        spec.runtime_info.sw.tes.hs_output_cp_stride = compiled.sw.tes.hs_output_cp_stride;
    } else if (compiled.sw_stage == Shader::SwStage::TessellationControl) {
        spec.runtime_info.sw.tcs.ls_stride = compiled.sw.tcs.ls_stride;
        spec.runtime_info.sw.tcs.hs_output_cp_stride = compiled.sw.tcs.hs_output_cp_stride;
        spec.runtime_info.sw.tcs.hs_output_base = compiled.sw.tcs.hs_output_base;
    }
}

// PERF-GT7-111 : the precompile manifest. A record per translation queued for a worker:
// its inputs and the guest reads it made (descriptors, the SRT walker's output: values, no code),
// and its SPIR-V's hash. The code and the fetch shader go to a local capture, never into a record.
// SHADGT_MANIFEST_RECORD=1 writes them (FIX-SGT-364: off unless =1); SHADGT_MANIFEST_VERIFY=1
// translates every record again at start from the capture, replaying the reads, and compares the
// SPIR-V.
// shadGT: the frontend runs in QueueTranslation under the draw's state (OwnedTranslation), so its
// reads are logged there and the record is written by the worker once the SPIR-V is made.
// Format 3 adds the code's guest address (shadGT translates with pgm_base at it).
inline std::filesystem::path g_manifest_dir;
inline std::filesystem::path g_capture_dir;
// FEAT-GTS-470: <serial>-programs, the programs the launcher copies out of this PC's game files
// (adcpatch shadercodes/shaderprep: <hash>.bin, first instruction through the 32-byte footer).
inline std::filesystem::path g_programs_dir;

// FIX-SGT-364: off unless SHADGT_MANIFEST_RECORD=1 (FEAT-GTS-470 had it on by default). A stored
// translation's first use ran the frontend again on the command thread for its record, and every
// record and capture is a disk write during play. Pre-translation still reads the manifests there
// are.
inline bool ManifestRecordOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_MANIFEST_RECORD");
        return env && env[0] == '1';
    }();
    return on;
}

// FEAT-GTS-470: one manifest folder for every GPU (it was one per <vendor>-<device>). A record
// names the GPU that recorded it (format 4); records of the older per-GPU folders take it from
// the folder's name when they are merged in (MergeManifestFolders).
inline u32 g_manifest_vendor{}, g_manifest_device{}; // this GPU

struct ManifestRecord {
    u32 origin_vendor{}; ///< FEAT-GTS-470: the GPU that recorded it (0: unknown)
    u32 origin_device{};
    u32 hw_stage{};
    u32 sw_stage{};
    u64 hash{};
    u64 code_xxh{};
    u32 code_words{};
    u64 spv_xxh{};
    Shader::RuntimeInfo runtime_info{};
    std::array<u32, Shader::ShaderParams::NumShaderUserData> user_data{};
    u32 fetch_base = ~0u;
    u64 fetch_xxh{};
    u32 fetch_words{};
    Shader::Backend::Bindings start{};
    std::vector<Shader::Info::PinnedFetchSharp> pinned;
    std::vector<Common::GuestReadLog::Span> spans;
    std::vector<u8> bytes;
    // v2: the fetch shader's description, so no fetch code is needed to translate again.
    bool has_fetch_data = false;
    bool fetch_ok = false;
    u32 fetch_size = 0;
    s8 vertex_offset_sgpr = -1;
    s8 instance_offset_sgpr = -1;
    std::vector<Shader::Gcn::VertexAttribute> attributes;
    // v3: the code's guest address (Info::pgm_base when it was translated).
    u64 code_base = 0;
};

static constexpr char ManifestMagic[8] = {'R', 'Y', 'G', 'T', 'M', 'A', 'N', '1'};

template <typename T>
void PutPod(std::vector<u8>& out, const T& value) {
    const auto* p = reinterpret_cast<const u8*>(&value);
    out.insert(out.end(), p, p + sizeof(T));
}
template <typename T>
bool GetPod(const std::vector<u8>& in, size_t& at, T& value) {
    if (in.size() - at < sizeof(T)) return false;
    std::memcpy(&value, in.data() + at, sizeof(T));
    at += sizeof(T);
    return true;
}

inline bool WriteWords(const std::filesystem::path& file, std::span<const u32> words) {
    std::error_code ec;
    if (std::filesystem::exists(file, ec)) return true;
    std::filesystem::create_directories(file.parent_path(), ec);
    std::FILE* f = std::fopen(file.string().c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(words.data(), 4, words.size(), f) == words.size();
    std::fclose(f);
    return ok;
}

// A record's code: from the local capture or, when the capture doesn't have it (a manifest from
// elsewhere: records carry no code), from the program copied out of this PC's game files, cut to
// the record's length and taken only when its hash is the record's (FEAT-GTS-470).
struct ManifestRecord;

// The record file alone (FEAT-GTS-470: MergeManifestFolders writes records without their code).
inline bool WriteManifestRecordFile(const ManifestRecord& r) {
    std::vector<u8> out(ManifestMagic, ManifestMagic + sizeof(ManifestMagic));
    PutPod(out, u32{4});
    PutPod(out, r.hw_stage);
    PutPod(out, r.sw_stage);
    PutPod(out, r.hash);
    PutPod(out, r.code_xxh);
    PutPod(out, r.code_words);
    PutPod(out, r.spv_xxh);
    PutPod(out, r.runtime_info);
    PutPod(out, r.user_data);
    PutPod(out, r.fetch_base);
    PutPod(out, r.fetch_xxh);
    PutPod(out, r.fetch_words);
    PutPod(out, r.start);
    PutPod(out, u32(r.pinned.size()));
    for (const auto& pin : r.pinned) PutPod(out, pin);
    PutPod(out, u32(r.spans.size()));
    for (const auto& span : r.spans) {
        PutPod(out, span.address);
        PutPod(out, span.size);
    }
    PutPod(out, u32(r.bytes.size()));
    out.insert(out.end(), r.bytes.begin(), r.bytes.end());
    PutPod(out, u8(r.has_fetch_data));
    PutPod(out, u8(r.fetch_ok));
    PutPod(out, r.fetch_size);
    PutPod(out, r.vertex_offset_sgpr);
    PutPod(out, r.instance_offset_sgpr);
    PutPod(out, u32(r.attributes.size()));
    for (const auto& attribute : r.attributes) PutPod(out, attribute);
    PutPod(out, r.code_base);
    PutPod(out, r.origin_vendor); // format 4 (FEAT-GTS-470)
    PutPod(out, r.origin_device);
    const auto file = g_manifest_dir / fmt::format("{:016x}-{:016x}.rec", r.hash, r.spv_xxh);
    std::error_code ec;
    bool written = std::filesystem::exists(file, ec);
    if (!written) {
        std::filesystem::create_directories(file.parent_path(), ec);
        auto temporary = file;
        temporary += fmt::format(".{}", std::hash<std::thread::id>{}(std::this_thread::get_id()));
        if (std::FILE* f = std::fopen(temporary.string().c_str(), "wb")) {
            const bool ok = std::fwrite(out.data(), 1, out.size(), f) == out.size();
            std::fclose(f);
            if (ok) std::filesystem::rename(temporary, file, ec);
            if (!ok || ec) std::filesystem::remove(temporary, ec);
            written = ok && !ec;
        }
    }
    return written;
}

inline void WriteManifestRecord(const ManifestRecord& record, std::span<const u32> code,
                                std::span<const u32> fetch) {
    ManifestRecord r = record;
    if (r.origin_vendor == 0) { // recorded here
        r.origin_vendor = g_manifest_vendor;
        r.origin_device = g_manifest_device;
    }
    WriteManifestRecordFile(r);
    // The local capture: the game's code, for this PC only.
    WriteWords(g_capture_dir / fmt::format("{:016x}-{:016x}.code", r.hash, r.code_xxh), code);
    if (!fetch.empty()) {
        WriteWords(g_capture_dir / fmt::format("fetch-{:016x}.code", r.fetch_xxh), fetch);
    }
}

inline bool ReadManifestRecord(const std::filesystem::path& file, ManifestRecord& r) {
    std::vector<u8> in;
    if (std::FILE* f = std::fopen(file.string().c_str(), "rb")) {
        std::fseek(f, 0, SEEK_END);
        const long size = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        if (size > 0) {
            in.resize(size_t(size));
            if (std::fread(in.data(), 1, in.size(), f) != in.size()) in.clear();
        }
        std::fclose(f);
    }
    if (in.size() < sizeof(ManifestMagic) || std::memcmp(in.data(), ManifestMagic, 8) != 0) {
        return false;
    }
    size_t at = 8;
    u32 version = 0, pins = 0, spans = 0, bytes = 0;
    if (!GetPod(in, at, version) || version < 1 || version > 4 ||
        !GetPod(in, at, r.hw_stage) ||
        !GetPod(in, at, r.sw_stage) || !GetPod(in, at, r.hash) || !GetPod(in, at, r.code_xxh) ||
        !GetPod(in, at, r.code_words) || !GetPod(in, at, r.spv_xxh) ||
        !GetPod(in, at, r.runtime_info) || !GetPod(in, at, r.user_data) ||
        !GetPod(in, at, r.fetch_base) || !GetPod(in, at, r.fetch_xxh) ||
        !GetPod(in, at, r.fetch_words) || !GetPod(in, at, r.start) || !GetPod(in, at, pins) ||
        pins > 256) {
        return false;
    }
    r.pinned.resize(pins);
    for (auto& pin : r.pinned) {
        if (!GetPod(in, at, pin)) return false;
    }
    if (!GetPod(in, at, spans) || spans > 1u << 20) return false;
    r.spans.resize(spans);
    u32 offset = 0;
    for (auto& span : r.spans) {
        if (!GetPod(in, at, span.address) || !GetPod(in, at, span.size)) return false;
        span.offset = offset;
        offset += span.size;
    }
    if (!GetPod(in, at, bytes) || bytes != offset || in.size() - at < bytes) return false;
    r.bytes.assign(in.begin() + at, in.begin() + at + bytes);
    at += bytes;
    if (version == 1) return at == in.size();
    u8 has = 0, ok = 0;
    u32 count = 0;
    if (!GetPod(in, at, has) || !GetPod(in, at, ok) || !GetPod(in, at, r.fetch_size) ||
        !GetPod(in, at, r.vertex_offset_sgpr) || !GetPod(in, at, r.instance_offset_sgpr) ||
        !GetPod(in, at, count) || count > 64) {
        return false;
    }
    r.has_fetch_data = has != 0;
    r.fetch_ok = ok != 0;
    r.attributes.resize(count);
    for (auto& attribute : r.attributes) {
        if (!GetPod(in, at, attribute)) return false;
    }
    if (version >= 3 && !GetPod(in, at, r.code_base)) return false;
    if (version >= 4 && (!GetPod(in, at, r.origin_vendor) || !GetPod(in, at, r.origin_device))) {
        return false;
    }
    return at == in.size();
}

// Frontend resolution runs under the caller's captured draw state. Workers must
// never follow guest descriptor-table pointers after the handoff.
struct OwnedTranslation {
    Shader::Pools pools;
    Shader::RuntimeInfo compiled_runtime;
    std::optional<Shader::IR::Program> program;
    /// PERF-GTS-502: the first half of the translation, when the worker does the second.
    Shader::FrontendHandle front;
    /// PERF-GT7-111: the manifest record of this translation (its SPIR-V hash comes on the worker).
    std::unique_ptr<ManifestRecord> record;
    explicit OwnedTranslation(const Shader::RuntimeInfo& runtime) : compiled_runtime{runtime} {}
};

// DIAG-GT7-073 (port, diagnosis, SHADGT_DIAG_TRANSLATE_JOBS=1): each background translation,
// and why a finished one did not match the lookup that tried it.
inline bool TranslateJobsDiag() {
    static const bool enabled = [] {
        const char* env = Common::DiagEnv("SHADGT_DIAG_TRANSLATE_JOBS");
        return env && env[0] == '1';
    }();
    return enabled;
}

class PipelineCache::TranslateWorkers {
public:
    TranslateWorkers(const Shader::Profile& profile_, vk::Device device_, u32 count, bool keep_code_)
        : profile{profile_}, device{device_}, keep_code{keep_code_}, usual_count{count} {
        for (u32 i = 0; i < count; ++i) {
            threads.emplace_back([this, i](std::stop_token stop) { Run(stop, i); });
        }
    }
    /// FEAT-SGT-401: while the preparation tour runs in the menus, translations use every logical
    /// CPU: the workers past the usual ones are made the first time and only work while wide.
    void SetWide(bool on) {
        if (on) {
            std::scoped_lock lk{grow_mutex};
            const u32 every = std::max(2u, std::thread::hardware_concurrency());
            for (u32 i = static_cast<u32>(threads.size()); i < every; ++i) {
                try {
                    grown.store(true, std::memory_order_relaxed); // before the worker can wait
                    threads.emplace_back([this, i](std::stop_token stop) { Run(stop, i); });
                } catch (const std::system_error&) {
                    break;
                }
            }
        }
        {
            std::scoped_lock lk{mutex}; // a worker checks `wide` under it
            wide.store(on, std::memory_order_relaxed);
        }
        cv.notify_all();
    }
    ~TranslateWorkers() {
        for (auto& thread : threads) {
            thread.request_stop();
        }
        cv.notify_all();
    }

    void Prioritize(const std::shared_ptr<TranslateJob>& job) {
        {
            std::scoped_lock lk{mutex};
            RequireTranslation(queue, job);
        }
        Wake();
    }

    void Queue(std::shared_ptr<TranslateJob> job) {
        // PERF-GT7-114: a hull shader's draw always waits for its translation (its tessellation
        // factor writes keep it from being skipped, SHD-005), so it goes before the others, in
        // order, and is never dropped as too old: on a cold Monza race start 211 draws waited
        // 1.5 s for hull shaders queued behind ~2,500 newer jobs, one wait after another.
        // SHADGT_TRANSLATE_URGENT_HS=0: in the common queue, as before.
        static const bool urgent_hs = [] {
            const char* env = std::getenv("SHADGT_TRANSLATE_URGENT_HS");
            return !(env && env[0] == '0');
        }();
        {
            std::scoped_lock lk{mutex};
            job->queued_at = std::chrono::steady_clock::now();
            if (urgent_hs && job->sw_stage == Shader::SwStage::TessellationControl) {
                urgent.push_back(std::move(job));
            } else {
                EnqueueTranslation(queue, std::move(job), MaxAge().count() > 0);
            }
        }
        Wake();
    }

private:
    // FEAT-SGT-401: once SetWide made extra workers, one woken while not wide goes back to sleep:
    // a single wake-up could land on it and leave the job for the next one queued (a race's draw
    // waiting on its translation), so every worker is woken then.
    void Wake() {
        if (grown.load(std::memory_order_relaxed)) {
            cv.notify_all();
        } else {
            cv.notify_one();
        }
    }

    static std::chrono::milliseconds MaxAge() {
        static const auto max_age = [] {
            return ParseTranslationMaxAge(std::getenv("SHADGT_TRANSLATE_MAX_AGE_MS"));
        }();
        return max_age;
    }

    void Run(std::stop_token stop, u32 index) {
        Common::SetCurrentThreadName(fmt::format("shadGT:ShaderTranslate{}", index).c_str());
        if (Common::HybridCpu()) Common::PreferCompileCores();
        SCOPE_EXIT { Common::ReleaseCompileCores(); };
        Common::SetCurrentThreadPriority(Common::ThreadPriority::Normal);
        bool low_priority = false;
        while (!stop.stop_requested()) {
            std::shared_ptr<TranslateJob> job;
            bool expired = false;
            {
                std::unique_lock lk{mutex};
                cv.wait(lk, stop, [this, index] {
                    return (index < usual_count || wide.load(std::memory_order_relaxed)) &&
                           (!queue.empty() || !urgent.empty());
                });
                if (!urgent.empty()) {
                    job = std::move(urgent.front()); // PERF-GT7-114
                    urgent.pop_front();
                } else if (queue.empty()) {
                    continue;
                } else {
                    std::tie(job, expired) = TakeTranslation(queue, std::chrono::steady_clock::now(), MaxAge());
                }
            }
            if (expired) {
                job->new_shader_work.Release(); // FIX-SGT-411
                continue;
            }
            const bool want_low = Common::CompileThreadsLow();
            if (want_low != low_priority) {
                low_priority = want_low;
                Common::SetCurrentThreadPriority(want_low ? Common::ThreadPriority::Low
                                                          : Common::ThreadPriority::Normal);
            }
            try {
                // Release temporary IR allocations after each job, including failed jobs.
                Shader::Pools pools;
                Common::RecoverableScope recoverable;
                Translate(*job, pools);
            } catch (const std::bad_alloc&) {
                ReportShaderAllocationFailure(job->hw_stage, job->hash, job->code_base,
                                              job->code.size(), "background translation");
            } catch (const Common::RecoverableFailure& error) {
                LOG_WARNING(Render_Vulkan, "SHADER-WORKER-FAIL: shader {:#x}: {}", job->hash,
                            error.what());
            }
            // PERF-GTS-502: a failed job's IR (its second half may have failed here) goes now.
            job->prepared_translation.reset();
            {
                std::scoped_lock lk{job->mutex};
                if (!job->module) {
                    job->retry_after = std::chrono::steady_clock::now() + std::chrono::milliseconds{250};
                }
                job->done = true;
            }
            job->new_shader_work.Release(); // FIX-SGT-411
            job->cv.notify_all();
        }
    }

    void Translate(TranslateJob& job, Shader::Pools& pools) {
        TranslationActivity activity;
        auto prepared = std::static_pointer_cast<OwnedTranslation>(job.prepared_translation);
        ASSERT(prepared && (prepared->program || prepared->front) && job.info);
        auto& info = job.info;
        auto binding = job.start;
#ifndef NDEBUG
        const auto start = std::chrono::steady_clock::now();
#endif
        try {
            Common::RecoverableScope recoverable;
            if (prepared->front) {
                // PERF-GTS-502: the passes after the guest reads, here rather than on the command
                // thread.
                prepared->program.emplace(Shader::TranslateProgramBack(std::move(prepared->front)));
            }
            job.spv = Shader::Backend::SPIRV::EmitSPIRV(
                profile, prepared->compiled_runtime, *prepared->program, binding);
            job.spec = Shader::StageSpecialization(*info, job.runtime_info, profile, job.start,
                                                   info->translated_fetch_shader.get(), &prepared->compiled_runtime);
            KeepCompiledTessellationLayout(job.spec, prepared->compiled_runtime);
        } catch (const Common::RecoverableFailure&) {
            job.prepared_translation.reset();
            return;
        }
        if (prepared->record) {
            // PERF-GT7-111: the record of a translation that made its SPIR-V.
            prepared->record->spv_xxh = XXH3_64bits(job.spv.data(), job.spv.size() * sizeof(u32));
            try {
                WriteManifestRecord(*prepared->record, job.code, {});
            } catch (const std::exception& e) {
                LOG_WARNING(Render_Vulkan, "PERF-GT7-111: manifest record not written: {}",
                            e.what());
            }
        }
        job.prepared_translation.reset();
        if (!Common::PerfFeatureEnabled(44)) {
            info->resource_usage_known = false;
        }
        job.module = CompileSPV(job.spv, device, keep_code);
        if (TranslateJobsDiag()) { // DIAG-GT7-073 (port)
            LOG_WARNING(Render_Vulkan,
                        "DIAG-GT7-073: translated #{} age {:.0f} ms ahead {} {:#x} stage {} start "
                        "{}/{}, {} code words, spv {} words {:#x}, runtime {:#x}, user data {:#x}",
                        job.diag_id,
                        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                                  job.queued_at)
                            .count(),
                        job.diag_ahead, job.hash, u32(job.hw_stage), job.start.unified,
                        job.start.buffer, job.code.size(), job.spv.size(),
                        XXH3_64bits(job.spv.data(), job.spv.size() * sizeof(u32)),
                        XXH3_64bits(&job.runtime_info, sizeof(job.runtime_info)),
                        XXH3_64bits(job.user_data.data(), sizeof(job.user_data)));
        }
#ifndef NDEBUG
        job.translate_ms +=
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                .count();
#endif
    }

    const Shader::Profile& profile;
    vk::Device device;
    const bool keep_code;
    std::mutex mutex;
    std::condition_variable_any cv;
    std::deque<std::shared_ptr<TranslateJob>> queue;
    std::deque<std::shared_ptr<TranslateJob>> urgent; // PERF-GT7-114: hull shaders, first in order
    std::vector<std::jthread> threads;
    u32 usual_count{};          // FEAT-SGT-401: the workers made at start
    std::atomic<bool> wide{};   // FEAT-SGT-401: the ones past usual_count work
    std::atomic<bool> grown{};  // FEAT-SGT-401: there are workers past usual_count (Wake)
    std::mutex grow_mutex;      // FEAT-SGT-401: SetWide adds to `threads`
};


bool SaneTessConstants(const Shader::Info& hull, const AmdGpu::Liverpool* liverpool,
                              bool read_ahead); // FIX-058
#ifdef RYTY_GPU
void RytyWatchWrites(std::uint64_t address, std::uint32_t ms, std::string label); // DIAG-067
#endif

// PERF-098: precompile progress.
inline std::atomic<u64> g_precompile_total{};
inline std::atomic<u64> g_precompile_done{};
// FIX-GT7-897: why this start builds them, in words for the splash screen. The first reason stays:
// a new generation of files has no record yet either.
inline std::atomic<const char*> g_precompile_reason{""};
inline void SetPrecompileReason(const char* reason) {
    if (*g_precompile_reason.load(std::memory_order_relaxed) == 0) g_precompile_reason = reason;
}

// PERF-102: while the precompile runs at start, the game waits on the splash screen (its clocks
// held, so it sees no time pass), as if the splash screen were frozen until it is done.
inline std::atomic<bool> g_precompile_hold{};

// FEAT-GTS-470: when the hold was taken, for the splash's length in the log.
inline std::atomic<s64> g_precompile_hold_since_ms{};

// FIX-SGT-134: whether the hold paused the game's clock (PERF-102 without the start gate).
inline std::atomic<bool> g_precompile_hold_clock{};

// PERF-102: the game waits on the splash screen until the precompile is done (FIX-SGT-134: at the
// start gate, its clock running; else with its clock held).
inline void TakePrecompileHold(bool hold_clock) {
    if (!g_precompile_hold.exchange(true)) {
        g_precompile_hold_since_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        if (hold_clock) {
            g_precompile_hold_clock = true;
            Common::GuestClock::TakeHold();
        }
        LOG_WARNING(Render_Vulkan, "PERF-102: the game waits on the splash screen for the precompile");
    }
}

// PERF-103: compile slow motion. While draws are skipped because their pipeline is still being
// built, the guest clocks run at a quarter speed: held 3 ms of every 4 (no vblank passes while
// held, so the game's frame rate drops with it), so a long compile looks like slow motion.
inline std::atomic<s64> g_last_skip_ns{};

inline u32 CompileMode() {
#ifdef RYTY_GPU
    static const u32 mode = static_cast<u32>(std::clamp(EmulatorSettings.GetCompileMode(), 0, 2));
    return mode;
#else
    return 2;
#endif
}

#ifdef RYTY_GPU
bool RytyGtsInRace(); // FIX-110, ryty_game_patch.cpp
bool RytyRaceRunning();     // GAME-006, ryty_game_patch.cpp
bool RytyRaceStartSignal(); // GAME-006
#endif

// FEAT-GTS-469: the manifest pre-translation's progress, for its bar (ryty_entry.cpp).
inline std::atomic<u64> g_pretranslate_total{};
inline std::atomic<u64> g_pretranslate_done{};
inline std::atomic<bool> g_pretranslate_active{};
// FEAT-GTS-469: from the thread's start to its end (including its first wait), so the splash
// precompile can wait for it and compile what it translated.
inline std::atomic<bool> g_pretranslate_pending{};

// FEAT-SGT-118: the splash's compute builds, a step of their own on its bar. Added to the
// translations' count, they took the bar back from 100%.
inline std::atomic<u64> g_compute_ahead_total{};
inline std::atomic<u64> g_compute_ahead_done{};
inline std::atomic<bool> g_compute_ahead_active{};

// PERF-019: worker threads that build graphics pipelines ahead of the draws that need them.
// PERF-038: stored pipelines are built in the background on a few of them, at low priority.
// PERF-GT7-019: read metadata and prefetch bounded SPIR-V files off the recorder.
class PipelineCache::StoreReaders {
public:
    StoreReaders(u32 count, PipelineCache& owner)
        : readers(count, [](u64 hash) { return ReadStoredListing(hash); },
            [&owner](u64 hash, size_t index) {
                std::vector<u32> words;
                Storage::DataBase::Instance().Load(Storage::BlobType::ShaderBinary,
                    fmt::format("{:#018x}_{}", hash, index), words);
                owner.PrefetchStoredModule(hash, index, words); // PERF-GT7-118
            }, [](u32 index) {
                Common::SetCurrentThreadName(fmt::format("shadGT:ShaderStore{}", index).c_str());
            }) {}
    std::future<StoredListing> List(u64 hash) { return readers.List(hash); }
    bool Prioritize(u64 hash) { return readers.Prioritize(hash); } // FIX-SGT-048
private:
    ShaderStoreReaders<StoredListing> readers;
};

// FIX-SGT-146: AMD's shader compiler stops the whole process when an allocation fails ("LLVM
// ERROR: out of memory", RyGT #101: RX 9070 XT, 32 GB, on the pre-race screen after a race,
// after the 8-wide backlog had ended). Nothing can catch that, so builds wait for room instead:
// one always runs, each further one only while the system's free commit (RAM plus page file
// left) stays above a reserve plus a share per build. SHADGT_COMPILE_RESERVE_MB=<n> sets the
// reserve (2048 by default, 0 = no check), SHADGT_COMPILE_BUILD_MB=<n> the share (1024).
class CompileMemoryGate {
public:
    void Enter() {
        if (ReserveMb() == 0) {
            running.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        std::unique_lock lk{mutex};
        if (running.load(std::memory_order_relaxed) > 0 && !Fits()) {
            // A waiting build owns nothing yet (shared libraries are claimed while a build runs,
            // PERF-GT7-041), so running builds never wait for it. The cap is only a safety net,
            // and lets one waiter through a second, so a burst of waiters doesn't start at once.
            constexpr auto MaxWait = std::chrono::seconds{30};
            const auto start = std::chrono::steady_clock::now();
            bool fits = false;
            while (!(fits = running.load(std::memory_order_relaxed) == 0 || Fits())) {
                const auto now = std::chrono::steady_clock::now();
                if (now - start >= MaxWait && now - last_forced >= std::chrono::seconds{1}) {
                    last_forced = now;
                    break;
                }
                cv.wait_for(lk, std::chrono::milliseconds{100});
            }
            const double waited = std::chrono::duration<double>(
                                      std::chrono::steady_clock::now() - start)
                                      .count();
            if (const u32 n = ++waits; n <= 10 || n % 200 == 0) {
                LOG_WARNING(Render_Vulkan,
                            "FIX-SGT-146: a pipeline build waited {:.2f} s for memory{} ({} "
                            "running, {} MB free commit, {} MB more as page files grow, {} MB "
                            "free RAM; {} waits)",
                            waited, fits ? "" : ", then went ahead",
                            running.load(std::memory_order_relaxed), free_commit_mb, growth_mb,
                            free_phys_mb, n);
            }
        }
        running.fetch_add(1, std::memory_order_relaxed);
    }
    void Leave() {
        running.fetch_sub(1, std::memory_order_relaxed);
        cv.notify_all();
    }

private:
    /// Under the mutex: room for one more build beside those running.
    bool Fits() {
#ifdef _WIN32
        MEMORYSTATUSEX memory{sizeof(memory)};
        if (!GlobalMemoryStatusEx(&memory)) return true;
        free_commit_mb = memory.ullAvailPageFile >> 20;
        free_phys_mb = memory.ullAvailPhys >> 20;
        const u64 running_now = running.load(std::memory_order_relaxed);
        return free_commit_mb + PageFileGrowthMb(memory.ullTotalPhys >> 20) >=
               ReserveMb() + (running_now + 1) * BuildMb();
#else
        return true;
#endif
    }
#ifdef _WIN32
    // FIX-SGT-359: what the page files can still give by growing (MB), counted as free commit.
    // A system-managed page file starts small: 5 GB on a 31 GB laptop (2026-12-06) left 7.5 GB of
    // free commit with 11 GB of RAM free, and the gate let 4 of 16 startup workers build (23
    // pipelines a second instead of ~450). Windows grows a page file up to its maximum (system-
    // managed: 3 x RAM, 4 GB at least, at most an eighth of its volume), into the volume's free
    // space. Under the mutex; looked at again every 5 s.
    u64 PageFileGrowthMb(u64 ram_mb) {
        const auto now = std::chrono::steady_clock::now();
        if (growth_known && now - growth_checked < std::chrono::seconds{5}) return growth_mb;
        growth_known = true;
        growth_checked = now;
        growth_mb = ComputePageFileGrowthMb(ram_mb);
        static bool logged = false;
        if (!std::exchange(logged, true)) {
            LOG_INFO(Render_Vulkan, "FIX-SGT-359: page files can grow by {} MB; counted as free "
                     "commit by the pipeline builds' memory gate", growth_mb);
        }
        return growth_mb;
    }
    static std::vector<std::wstring> RegistryLines(const wchar_t* value) {
        constexpr const wchar_t* key =
            L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Memory Management";
        DWORD bytes = 0;
        if (RegGetValueW(HKEY_LOCAL_MACHINE, key, value, RRF_RT_REG_MULTI_SZ, nullptr, nullptr,
                         &bytes) != ERROR_SUCCESS || bytes == 0) {
            return {};
        }
        std::wstring data(bytes / sizeof(wchar_t) + 1, L'\0');
        if (RegGetValueW(HKEY_LOCAL_MACHINE, key, value, RRF_RT_REG_MULTI_SZ, nullptr, data.data(),
                         &bytes) != ERROR_SUCCESS) {
            return {};
        }
        std::vector<std::wstring> lines;
        for (const wchar_t* at = data.c_str(); *at; at += std::wcslen(at) + 1) lines.emplace_back(at);
        return lines;
    }
    static u64 ComputePageFileGrowthMb(u64 ram_mb) {
        // PagingFiles: "<path> <min MB> <max MB>" ("0 0" or no sizes: system-managed; "?:\..."
        // every drive, automatic). ExistingPageFiles: the files in use ("\??\C:\pagefile.sys").
        const auto configured = RegistryLines(L"PagingFiles");
        u64 growth = 0;
        for (std::wstring path : RegistryLines(L"ExistingPageFiles")) {
            if (path.starts_with(L"\\??\\")) path.erase(0, 4);
            if (path.size() < 3 || path[1] != L':') continue;
            u64 max_mb = 0;
            for (const auto& line : configured) {
                const auto space = line.find(L' ');
                const std::wstring name = line.substr(0, space);
                const bool automatic = name.starts_with(L"?:");
                if (!automatic && _wcsicmp(name.c_str(), path.c_str()) != 0) continue;
                unsigned long long low = 0, high = 0;
                if (!automatic && space != std::wstring::npos) {
                    std::swscanf(line.c_str() + space, L"%llu %llu", &low, &high);
                }
                max_mb = high; // 0: system-managed
                break;
            }
            const std::wstring root = path.substr(0, 3);
            ULARGE_INTEGER free_bytes{}, total_bytes{};
            if (!GetDiskFreeSpaceExW(root.c_str(), &free_bytes, &total_bytes, nullptr)) continue;
            if (max_mb == 0) {
                max_mb = std::min(std::max<u64>(3 * ram_mb, 4096), (total_bytes.QuadPart >> 20) / 8);
            }
            WIN32_FIND_DATAW found{};
            const HANDLE find = FindFirstFileW(path.c_str(), &found);
            if (find == INVALID_HANDLE_VALUE) continue;
            FindClose(find);
            const u64 now_mb = ((u64(found.nFileSizeHigh) << 32) | found.nFileSizeLow) >> 20;
            const u64 disk_mb = free_bytes.QuadPart >> 20;
            constexpr u64 DiskSpareMb = 2048; // the volume isn't filled to its last byte
            if (max_mb > now_mb && disk_mb > DiskSpareMb) {
                growth += std::min(max_mb - now_mb, disk_mb - DiskSpareMb);
            }
        }
        return growth;
    }
#endif
    static u64 EnvMb(const char* name, u64 fallback) {
        if (const char* env = std::getenv(name); env && *env) {
            return std::strtoull(env, nullptr, 10);
        }
        return fallback;
    }
    static u64 ReserveMb() {
        static const u64 mb = EnvMb("SHADGT_COMPILE_RESERVE_MB", 2048);
        return mb;
    }
    static u64 BuildMb() {
        static const u64 mb = EnvMb("SHADGT_COMPILE_BUILD_MB", 1024);
        return mb;
    }

    std::mutex mutex;
    std::condition_variable cv;
    std::atomic<u32> running{};
    u32 waits{};
    std::chrono::steady_clock::time_point last_forced{};
    u64 free_commit_mb{};
    u64 free_phys_mb{};
    u64 growth_mb{}; // FIX-SGT-359
    bool growth_known{};
    std::chrono::steady_clock::time_point growth_checked{};
};

class PipelineCache::PipelineBuildWorkers {
public:
    PipelineBuildWorkers()
        : queue{NumWorkers(), std::max(1u, NumWorkers() / 4), StartupWorkers()} {
        // Translation and pipeline pools share a topology-derived CPU budget.
        // Idle workers sleep; compiler priority leaves critical game threads first choice.
        // PERF-GT7-806: SHADGT_STORED_BUILDS=<n>: how many stored pipelines load at once (4).
        const char* stored = std::getenv("SHADGT_STORED_BUILDS");
        queue.SetStoredLimit(stored && *stored ? u32(std::strtoul(stored, nullptr, 10)) : 4u);
        for (u32 i = 0; i < NumWorkers(); ++i) {
            threads.emplace_back([this](std::stop_token stop) { Work(stop); });
        }
    }
    ~PipelineBuildWorkers() {
        if (catch_up) SetCatchUpPolicy(false);
        if (backlog) Common::SetCompileBacklog(false); // FIX-GT7-106 (port)
        if (in_play) Common::SetCompileInPlay(false);  // FIX-GT7-109 (port)
        if (boost_wide) Common::SetCompileCoresWide(false); // FEAT-GTS-470
        for (auto& thread : threads) {
            thread.request_stop();
        }
        queue.NotifyAll();
    }

    // FEAT-SGT-324: a job runs for the tour step it was queued in (its files and failures are that
    // step's, however late it runs).
    // FEAT-SGT-327: a job of a tour step yields to the others in a race (BuildQueue::Push).
    void NotifyAll() { queue.NotifyAll(); } // FEAT-SGT-385
    // FEAT-SGT-385: `on_screen`: a draw skipped again asks for it, so it's on screen, the menu's
    // as much as the tour's: never one of the tour's jobs that yield.
    void Push(std::function<void()>&& job, BuildQueue::Kind kind, bool heavy = false, bool on_screen = false) {
        // An urgent job is one the game waits for (a compute dispatch out of a race, a draw that
        // isn't skipped): never one that yields, or the game hung seconds behind the others.
        const bool of_step = ShaderCapture::TourStep().has_value();
        const bool tour = !on_screen && kind != BuildQueue::Kind::Urgent && of_step;
        if (of_step) {
            // FEAT-SGT-388: counted over when the job ends, whether it ran or was dropped.
            g_tour_builds_queued.fetch_add(1, std::memory_order_relaxed);
            std::shared_ptr<void> over{nullptr, [](void*) {
                g_tour_builds_done.fetch_add(1, std::memory_order_relaxed);
            }};
            job = [over = std::move(over), job = std::move(job)] { job(); };
        }
        queue.Push(ShaderCapture::WithTourStep(std::move(job)), kind, heavy, tour);
    }
    void PushBackground(std::function<void()>&& job, bool heavy = false) {
        queue.Push(ShaderCapture::WithTourStep(std::move(job)), BuildQueue::Kind::Background, heavy);
    }
    /// PERF-GT7-810: a race's stored pipelines (never one of the tour's jobs).
    void PushPreload(std::function<void()>&& job) {
        queue.Push(std::move(job), BuildQueue::Kind::Preload);
    }
    /// At most `width` of them at once, beside the usual workers (catch_up_mutex held to grow; after
    /// the splash there are threads enough and only the limit changes).
    bool SetPreload(u32 width) {
        if (!TryGrowCompileWorkers(threads, std::min(NumWorkers() + width, std::max(NumWorkers(), StartupWorkers())), [this] {
                threads.emplace_back([this](std::stop_token stop) { Work(stop); });
            })) {
            return false;
        }
        queue.SetPreloadLimit(width);
        return true;
    }
    void PauseBackground(BuildQueue::Clock::time_point until) {
        queue.PauseBackground(until);
    }
    void SetBoost(bool on) {
        if (on && threads.size() < StartupWorkers()) {
            // Only startup creates extra workers. They sleep behind the shared
            // gameplay admission limit after the splash screen ends.
            const auto previous = threads.size();
            while (threads.size() < StartupWorkers()) {
                threads.emplace_back([this](std::stop_token stop) { Work(stop); });
            }
            LOG_INFO(Render_Vulkan, "PRECOMPILE-CPU: {} startup workers (was {}); "
                     "{} gameplay pipeline workers; heavy limit {}",
                     threads.size(), previous, NumWorkers(), CompilerWorkerBudget::HeavyQueueLimit());
        }
        queue.SetBoost(on);
        // FEAT-GTS-470: while the splash precompile runs, the game is held: compiles use every
        // core. PERF-GT7-024 keeps them on the compile cores (3 of 8 on a Ryzen 7 7745HX) for
        // play; there 16 startup workers shared 6 logical processors at half the CPU, each
        // build taking ~2 s on a Radeon 610M. Counted as SetCompileCoresWide's other callers.
        if (on != boost_wide) {
            boost_wide = on;
            Common::SetCompileCoresWide(on);
        }
    }
    static u32 UsualWidth() { return NumWorkers(); }
    void SetPace(u32 limit) { queue.SetReadAheadLimit(limit); }
    // SetCatchUp, SetBacklog and SetInPlay are called from UpdateCatchUp only (catch_up_mutex).
    bool SetCatchUp(bool on) {
        if (on == catch_up) return true;
        if (on) {
            if (!GrowExtraWorkers()) {
                LOG_WARNING(Render_Vulkan, "Catch-up workers unavailable; retaining normal admission");
                return false;
            }
            SetCatchUpPolicy(true);
            catch_up = true;
            ApplyLimit();
        } else {
            catch_up = false;
            ApplyLimit();
            SetCatchUpPolicy(false);
        }
        return true;
    }
    /// FIX-GT7-106 (port): many draws on screen wait for their pipelines (outside play): as wide
    /// as a catch-up, on every core below normal priority (Common::SetCompileBacklog).
    bool SetBacklog(bool on) {
        if (on == backlog) return true;
        if (on && !GrowExtraWorkers()) return false;
        backlog = on;
        ApplyLimit();
        Common::SetCompileBacklog(on);
        return true;
    }
    /// FIX-GT7-109 (port): in play (a race), no more than PlayWidth builds at once, whatever
    /// waits, and the driver's compiler threads stay on the compile cores.
    void SetInPlay(bool on) {
        if (!NarrowInPlay()) on = false;
        if (on == in_play) return;
        in_play = on;
        ApplyLimit();
        Common::SetCompileInPlay(on);
    }
    bool Busy() { return queue.Busy(); }

    size_t BackgroundQueued() {
        return queue.BackgroundQueued();
    }
    bool ForegroundIdle() {
        return queue.ForegroundIdle();
    }
    size_t Pending() {
        return queue.Pending(); // DIAG-GT7-012 (port)
    }

private:
    static void SetCatchUpPolicy(bool on) {
        static const bool low = [] {
            const char* value = std::getenv("SHADGT_CATCH_UP_LOW");
            return !(value && value[0] == '0');
        }();
        if (low) Common::SetCompileCatchUp(on);
        else Common::SetCompileCoresWide(on);
    }

    /// PERF-GT7-029: a catch-up's width; FIX-GT7-106 (port): a backlog's too.
    static u32 ExtraWidth() {
        return std::max(NumWorkers(), std::min(8u, StartupWorkers()));
    }
    bool GrowExtraWorkers() {
        return TryGrowCompileWorkers(threads, ExtraWidth(), [this] {
            threads.emplace_back([this](std::stop_token stop) { Work(stop); });
        });
    }
    // FIX-GT7-109 (port): measured on GT7 only. With 4 builds at once in a race the recorder's
    // submits waited in the driver behind the compiles (frames of 60-115 ms on a new track);
    // 2 at once did not. GT Sport's races keep going on skipped draws with their own pacing
    // (PERF-GT7-034's step back) and were never measured narrowed.
    // PERF-GTS-489: 2 at once is the default for both games; it is what took the compile stutter
    // out of play. SHADGT_COMPILE_PLAY_WIDTH=<n> narrows to n; 0: never.
    // FIX-SGT-125: not with "Pause the game" (compile mode 0). The game waits for the builds
    // there, so no submit of its competes with them, and 2 at once only made each pause longer
    // (an RDNA2 iGPU sat 10 s of every 10 in build waits). An explicit width still applies.
    static bool NarrowInPlay() {
        static const bool on = [] {
            const char* env = std::getenv("SHADGT_COMPILE_PLAY_WIDTH");
            if (env && *env) return std::strtoul(env, nullptr, 10) != 0;
            return CompileMode() != 0;
        }();
        return on;
    }
    static u32 PlayWidth() {
        static const u32 width = [] {
            u32 n = 2;
            if (const char* env = std::getenv("SHADGT_COMPILE_PLAY_WIDTH"); env && *env) {
                n = u32(std::strtoul(env, nullptr, 10));
            }
            return std::clamp(n, 1u, NumWorkers());
        }();
        return width;
    }
    void ApplyLimit() {
        queue.SetForegroundLimit(in_play                ? PlayWidth()
                                 : catch_up || backlog ? ExtraWidth()
                                                       : NumWorkers());
    }

    static u32 NumWorkers() {
        return CompilerWorkerBudget::ForLogicalThreads(
            std::thread::hardware_concurrency()).pipeline;
    }

    static u32 StartupWorkers() {
        return CompilerWorkerBudget::StartupPipelineWorkers(std::thread::hardware_concurrency());
    }

    void Work(std::stop_token stop) {
        Common::SetCurrentThreadName("shadGT:PipelineBuild");
        Common::PreferCompileCores();
        SCOPE_EXIT { Common::ReleaseCompileCores(); };
        bool all_cores = false;
        bool low_priority = false;
        bool backlog = false;
        static const bool backlog_cores = Common::PerfFeatureEnabled(160);
        while (true) {
            BuildQueue::Job job;
            bool background = false, heavy = false, read_ahead = false, stored = false, preload = false;
            if (!queue.Pop(job, background, stop, &heavy, &read_ahead, &stored, &preload)) {
                return;
            }
            if (backlog_cores) {
                const size_t pending = queue.Pending();
                if (pending >= 16) backlog = true;
                else if (pending <= 2) backlog = false;
            }
            const bool want_all = (backlog && Common::HybridCpu()) || Common::CompileCoresWide() ||
                                  (preload && !g_game_in_play.load(std::memory_order_relaxed)); // PERF-GT7-810
            if (want_all != all_cores) {
                all_cores = want_all;
                if (all_cores) Common::ReleaseCompileCores();
                else Common::PreferCompileCores();
            }
            const bool want_low = preload || backlog || Common::CompileThreadsLow();
            if (want_low != low_priority) {
                low_priority = want_low;
                Common::SetCurrentThreadPriority(want_low ? Common::ThreadPriority::Low
                                                          : Common::ThreadPriority::Normal);
            }
            {
                memory_gate.Enter(); // FIX-SGT-146
                SCOPE_EXIT { memory_gate.Leave(); };
                job();
            }
            if (preload) {
                queue.FinishedPreload(); // PERF-GT7-810
            } else if (stored) {
                queue.FinishedStored(); // PERF-GT7-806
            } else if (background) {
                queue.FinishedBackground(heavy);
            } else {
                queue.FinishedForeground(heavy, read_ahead);
            }
        }
    }

    BuildQueue queue;
    CompileMemoryGate memory_gate; // FIX-SGT-146
    std::vector<std::jthread> threads;
    bool catch_up{};
    bool backlog{}; ///< FIX-GT7-106 (port)
    bool in_play{}; ///< FIX-GT7-109 (port)
    bool boost_wide{}; // FEAT-GTS-470: SetBoost widened the compile cores
};

// PERF-019: what a worker needs to build one graphics pipeline. The shader infos are copied
// (with their user data) because the command thread keeps changing the cached ones.
struct PipelineCache::PipelineBuild {
    std::optional<u32> tour_step = ShaderCapture::TourStep(); // FEAT-SGT-324: the draw's
    GraphicsPipelineKey key{};
    std::array<Shader::Info, MaxShaderStages> info_copies{};
    std::array<std::vector<u32>, MaxShaderStages> user_data{};
    std::array<const Shader::Info*, MaxShaderStages> infos{};
    std::array<Shader::RuntimeInfo, MaxShaderStages> runtime_infos{};
    std::optional<Shader::Gcn::FetchShaderData> fetch;
    std::array<vk::ShaderModule, MaxShaderStages> modules{};
    GraphicsPipeline::SerializationSupport sdata{};
    std::unique_ptr<GraphicsPipeline> pipeline;
    std::promise<void> promise;
    std::shared_future<void> done;
    std::chrono::steady_clock::time_point queued;
    std::atomic<bool> urgent{};
    // PERF-038: a stored pipeline built in the background (no runtime shader state needed).
    bool preloading{};
    bool race{}; ///< PERF-GT7-810: preloaded for a race
    std::atomic<bool> stored_first{}; ///< PERF-GT7-810: moved to the stored lane once (WaitForStored)
    std::atomic<u32> stored_waited_us{}; ///< PERF-GT7-810: what draws have waited for it (WaitForStored)
    // FEAT-GTS-470: a precompile build of only the stage libraries (PrecompileLibrariesOnly).
    bool libraries_only{};
    bool try_whole_binary{}; // PERF-SGT-471: a released RDNA2 pipeline, checked before queueing.
    // FIX-SGT-440: the precompile's stored key name, for the record of builds finished so far.
    std::string stored_name;
    // FIX-SGT-086: built for a draw of the game (on demand or read ahead from the command stream,
    // not a legacy key): its key is stored once it is built, whether or not a draw installs it.
    bool remember{};
    // PERF-076: a new pipeline its draws skip until a worker has built it.
    bool async{};
    u32 required_waiters{}; // lookup mutex only; never touched by compiler workers
    // A worker claims the build once; cancellation claims an unstarted job without compiling.
    std::atomic<bool> started{};
    std::atomic<bool> bumped{};
    // FIX-SGT-048: queued once more at the front (PromoteSkippedBuild).
    std::atomic<bool> promoted{};
    std::atomic<u64> skips{};
    std::atomic<s64> last_skip_ms{};
    // The cached infos the copies were made from; the pipeline points at them once built.
    std::array<const Shader::Info*, MaxShaderStages> canonical{};
    // FIX-SGT-411: a build of a draw with a shader new to this session, counted for the compile
    // notice until it is built or cancelled (not while a built one waits for its draw).
    NewShaderWork new_shader_work;
};

using Shader::HwStage;
using Shader::SwStage;

inline bool WarmComputeOn() {
    static const bool on = [] { const char* p = std::getenv("SHADGT_WARM_COMPUTE");
                                return !(p && p[0] == '0'); }();
    return on;
}

// PERF-GT7-032 (port): a build the GPU's commands wait for runs above normal priority off the
// compile cores while the other compiles stay there below normal (Common::BeginForegroundCompile).
// In a GT7 race on a new track two compute pipelines took 1.3-1.6 s each beside a catch-up's
// compiles on every core. SHADGT_FOREGROUND_COMPILE=0: built as the other compiles are.
inline bool ForegroundCompileOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_FOREGROUND_COMPILE");
        return !(env && env[0] == '0');
    }();
    return on;
}


size_t UnoccupiedShaderSlot(u64 pgm_hash, size_t candidate); // PERF-GT7-117

// FIX-SGT-097: pre-translation writes each translation itself, before recipe-perms.txt names it and
// before the precompile stops waiting for it. Queued for the store's one writer, 26,624 of 73,754
// translations were still missing when the game stopped, some 76 s after it said it was done, and
// the precompile had skipped 2,224 of 2,987 pipelines (one run on an RTX 4070 / Ryzen 7 8700G,
// with other builds running meanwhile). SHADGT_PRETRANSLATE_WRITE_NOW=0: queued as before.
inline bool PretranslateWritesNow() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_PRETRANSLATE_WRITE_NOW");
        return !(env && env[0] == '0') && !EmulatorSettings.IsPipelineCacheArchived();
    }();
    return on;
}

// PERF-GTS-490: a stored translation keeps its direct paths though the learned file says a buffer
// is never read in place (SHADGT_KEEP_DIRECT_TRANSLATIONS=0: refused, PERF-GTS-479's strict rule).
inline bool KeepDirectTranslations() {
    static const bool keep = [] {
        const char* env = std::getenv("SHADGT_KEEP_DIRECT_TRANSLATIONS");
        return !(env && env[0] == '0');
    }();
    return keep;
}

// Preserve any cache that could not be verified or safely quarantined this run.
inline std::atomic<bool> rejected_driver_cache{false};

// FEAT-GTS-470 (SHADGT_DIAG_PRECOMPILE=1): the splash precompile's throughput, logged every
// 5 s from IdlePrewarm: are the workers starved (few builds in flight) or blocked (many in flight,
// each slower), e.g. on a lock in the driver.
inline bool DiagPrecompile() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_DIAG_PRECOMPILE");
        return env && env[0] == '1';
    }();
    return on;
}
inline std::atomic<u32> g_diag_in_flight{};
inline std::atomic<u64> g_diag_built{}, g_diag_build_us{}, g_diag_installed{}, g_diag_install_us{};

// Required-build context is local to this translation unit and restored after nested waits.
inline thread_local const std::shared_future<void>* t_required_pipeline_build = nullptr;
inline thread_local std::unique_lock<LookupLock>* t_required_lookup_lock = nullptr;
inline bool UnlockedShadersEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("SHADGT_ONE_OFF_SHADERS_UNLOCKED");
        return !value || value[0] != '0';
    }();
    return enabled;
}

inline bool RetryBlockedReadAhead() {
    static const bool enabled = [] {
        const char* value = std::getenv("SHADGT_READ_AHEAD_RETRY");
        return !value || value[0] != '0';
    }();
    return enabled;
}

// DIAG-GTS-515: out of races (menus, loads), the draws that waited for their new pipeline
// instead of being skipped, by the rule that made them wait, and how long: every 10 s a summary,
// and a line for each wait of 20 ms or more (64 at most). At a car selection (GT Sport) or GT7's
// dealership every new car stopped the menu (RECHERCHE-MENUS-FROIDS.md). Waits under 1 ms (the
// pipeline was ready within the quick wait) are not counted.
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-356: diagnostics builds only
namespace MenuWaits {
constexpr std::array<const char*, 10> kNames{
    "legacy translations", "writes memory",     "capture or menu policy", "one-off picture (FIX-198)",
    "rebuild (FIX-GTS-498)", "GT7 one-shot shader", "depth only",          "learned one-off",
    "tessellation",          "other"};
inline std::array<std::atomic<u64>, 10> count{};
inline std::array<std::atomic<u64>, 10> us{};
inline std::atomic<s64> last_ms{0};
inline std::atomic<u32> lines{0};
} // namespace MenuWaits

struct PipelineCache::MenuWaitTally {
    MenuWaitTally(bool on_, u32 reason_, u64 hash_, const AmdGpu::Regs& regs)
        : on{on_}, reason{std::min<u32>(reason_, 9)}, hash{hash_},
          start{std::chrono::steady_clock::now()} {
        if (on && regs.depth_buffer.DepthValid()) {
            depth = regs.depth_buffer.DepthAddress();
            width = regs.depth_buffer.Pitch();
            height = regs.depth_buffer.Height();
        }
    }
    ~MenuWaitTally() {
        if (!on) {
            return;
        }
        using namespace std::chrono;
        const auto now = steady_clock::now();
        const u64 waited = u64(duration_cast<microseconds>(now - start).count());
        if (waited < 1000) {
            return;
        }
        MenuWaits::count[reason].fetch_add(1, std::memory_order_relaxed);
        MenuWaits::us[reason].fetch_add(waited, std::memory_order_relaxed);
        if (waited >= 20000 && MenuWaits::lines.fetch_add(1, std::memory_order_relaxed) < 64) {
            LOG_WARNING(Render_Vulkan,
                        "DIAG-GTS-515: a draw waited {:.1f} ms for its new pipeline {:#x} out of "
                        "a race: {}; depth {:#x} {}x{}",
                        waited / 1000.0, hash, MenuWaits::kNames[reason], depth, width, height);
        }
        const s64 ms = duration_cast<milliseconds>(now.time_since_epoch()).count();
        s64 last = MenuWaits::last_ms.load(std::memory_order_relaxed);
        if (last == 0) {
            MenuWaits::last_ms.compare_exchange_strong(last, ms, std::memory_order_relaxed);
            return;
        }
        if (ms - last < 10000 || !MenuWaits::last_ms.compare_exchange_strong(last, ms)) {
            return;
        }
        std::string text;
        for (u32 i = 0; i < MenuWaits::kNames.size(); ++i) {
            const u64 n = MenuWaits::count[i].exchange(0, std::memory_order_relaxed);
            const u64 t = MenuWaits::us[i].exchange(0, std::memory_order_relaxed);
            if (n != 0) {
                text += fmt::format("{}{} {} ({:.0f} ms)", text.empty() ? "" : ", ",
                                    MenuWaits::kNames[i], n, t / 1000.0);
            }
        }
        LOG_WARNING(Render_Vulkan,
                    "DIAG-GTS-515: out of races, draws that waited for their new pipeline in the "
                    "last {} s: {}",
                    (ms - last) / 1000, text);
    }
    bool on;
    u32 reason;
    u64 hash;
    std::chrono::steady_clock::time_point start;
    VAddr depth{};
    u32 width{};
    u32 height{};
};
#endif

inline size_t UnoccupiedShaderSlot(u64 pgm_hash, size_t candidate) {
    auto& store = Storage::DataBase::Instance();
    if (!store.IsOpened()) return candidate;
    // Listings intentionally stop after gaps; probe the actual proposed slot
    // so a sparse foreign-engine entry cannot be overwritten.
    return FindUnusedStoredSlot(candidate, [&](size_t index) {
        return store.Exists(Storage::BlobType::ShaderMeta,
                            fmt::format("{:#018x}", HashCombine(pgm_hash, index))) ||
               store.Exists(Storage::BlobType::ShaderBinary,
                            fmt::format("{:#018x}_{}", pgm_hash, index));
    });
}

// PERF-038: one stored pipeline, read and parsed by the reader thread.
struct PipelineCache::PrewarmRecord {
    std::string name; // FIX-SGT-440: the stored key's name (g_<hash>)
    bool race{};      // PERF-GT7-810
    GraphicsPipelineKey key{};
    GraphicsPipeline::SerializationSupport sdata{};
    std::array<u64, MaxShaderStages> pgm{};
    std::array<size_t, MaxShaderStages> perm{};
    std::array<std::shared_ptr<const std::vector<u32>>, MaxShaderStages> spv{};
    std::vector<std::shared_ptr<const StoredListing>> listings;
};
u64 PrecompileKeep();

// FIX-GTS-468: the splash-screen precompile (GPU.precompile_shaders) builds every stored
// pipeline (11,066 in GT Sport on this PC) into pending_builds. Only a draw moved one into
// graphics_pipelines, so the thousands no draw used stayed in pending_builds for the whole
// session: their pipelines and stage libraries in RAM and VRAM, out of reach of
// TrimUnusedPipelines, which looks at graphics_pipelines only. Finished ones now move there
// at once, unused since their build, so the retention trim releases them under pressure in
// least-recently-built order, and a draw that needs one later finds it built.
// Past the first SHADGT_PRECOMPILE_KEEP, a finished pipeline is destroyed at once: no draw has
// bound it, and the driver's cache keeps what the precompile is for. Keeping ~15,000 live during
// the splash grew the driver's video memory for shader code by ~0.7 GB, which it kept after they
// were destroyed (RTX 4070 Laptop, 7.2 GB budget: races ran at 6.8 GB).
// Command thread, lookup mutex held (InstallPrewarmed's callers).
u64 PrecompileKeep();

inline bool LearnedOneOffWait(const AmdGpu::Regs& regs) {
    if (auto observer = CurrentOneOffObserver()) {
        const auto outputs = GetOneOffOutputs(regs);
        for (size_t i = 0; i < outputs.count; ++i) {
            if (observer->MustWait(outputs.keys[i])) return true;
        }
    }
    return false;
}

// FIX-058: GT Sport's race summary draws tessellated objects whose tessellation constants are
// garbage (strides of hundreds of MB). Hull shaders translated from them declared arrays of 200
// million entries, and the driver ran out of memory compiling their pipelines (the process went
// from 11 GB to 100 GB in seconds; the driver figure flickered while they built). Constants are
// sane when they fit the 64 KB of LDS they describe; draws with others are skipped.
// -DisablePerf 82 draws them.
#ifndef NDEBUG
// DIAG-063: the tessellation-constant V#s (HS user data 7..10) an indirect buffer sets, read
// from a copy of it.
inline std::vector<VAddr> TessBasesInIb(const u32* data, u32 dwords) {
    std::vector<u32> ib(dwords);
    Common::CopyGuest(ib.data(), data, ib.size() * sizeof(u32));
    std::vector<VAddr> bases;
    std::array<u32, 16> hs{};
    constexpr u32 HsUserData = 0x2D0C;
    const auto apply = [&](u32 first, std::span<const u32> values) {
        bool touched = false;
        for (u32 i = 0; i < values.size(); ++i) {
            if (first + i >= HsUserData + 7 && first + i < HsUserData + 11) {
                hs[first + i - HsUserData] = values[i];
                touched = true;
            }
        }
        if (touched && hs[9] == 3) {
            bases.push_back((VAddr(hs[8] & 0xffff) << 32) | hs[7]);
        }
    };
    std::span<const u32> rest{ib};
    while (!rest.empty()) {
        const u32 type = rest.front() >> 30;
        if (type == 2) {
            rest = rest.subspan(1);
        } else if (type == 0) {
            const u32 first = rest.front() & 0xffff;
            const u32 count = ((rest.front() >> 16) & 0x3fff) + 1;
            if (count + 1 > rest.size()) {
                break;
            }
            apply(first, rest.subspan(1, count));
            rest = rest.subspan(count + 1);
        } else if (type == 3) {
            const u32 count = ((rest.front() >> 16) & 0x3fff) + 1;
            const u32 opcode = (rest.front() >> 8) & 0xff;
            if (count + 1 > rest.size()) {
                break;
            }
            if (opcode == 0x76 && count >= 1) { // SET_SH_REG
                apply(0x2C00 + (rest[1] & 0xffff), rest.subspan(2, count - 1));
            }
            rest = rest.subspan(count + 1);
        } else {
            break;
        }
    }
    return bases;
}

// DIAG-063: whether the indirect buffer a draw came from changes after it was decoded, and the
// constant V#s it sets before and after.
inline void WatchIbAfterDecode(u32 n, bool sane, VAddr base) {
    const auto [ib, dwords] = AmdGpu::Liverpool::CurrentDecodeIb();
    if (!ib || dwords == 0 || dwords > 4'000'000) {
        LOG_WARNING(Render_Vulkan, "DIAG-063: {} draw {}: not inside an indirect buffer",
                    sane ? "sane" : "garbage", n);
        return;
    }
    std::vector<u32> before(dwords);
    Common::CopyGuest(before.data(), ib, before.size() * sizeof(u32));
    const auto bases_before = TessBasesInIb(ib, dwords);
    static std::atomic<u32> dumps{};
    if ((!sane || n == 5000) && dumps.fetch_add(1) < 6) {
        // DIAG-064: the indirect buffer and 64 KB around the constants, for offline study.
        const auto dir = Common::FS::GetUserPath(Common::FS::PathType::LogDir);
        const auto name = fmt::format("tess_{}_{}", sane ? "sane" : "garbage", n);
        if (std::ofstream f{dir / (name + "_ib.bin"), std::ios::binary}) {
            f.write(reinterpret_cast<const char*>(before.data()), before.size() * sizeof(u32));
        }
        std::vector<u8> around(64_KB);
        const VAddr from = base - 32_KB;
        Common::CopyGuest(around.data(), reinterpret_cast<const void*>(from), around.size());
        if (std::ofstream f{dir / (name + "_mem.bin"), std::ios::binary}) {
            f.write(reinterpret_cast<const char*>(around.data()), around.size());
        }
        LOG_WARNING(Render_Vulkan, "DIAG-064: {} draw {}: indirect buffer {:#x} ({} dwords) and "
                                   "memory from {:#x} saved as {}_*.bin",
                    sane ? "sane" : "garbage", n, reinterpret_cast<VAddr>(ib), dwords, from,
                    name);
    }
    std::thread([n, sane, base, ib, dwords, before = std::move(before), bases_before] {
        std::string timeline;
        for (const u32 ms : {1u, 3u, 10u, 30u}) {
            std::this_thread::sleep_until(std::chrono::steady_clock::now() +
                                          std::chrono::milliseconds(ms));
            std::vector<u32> now(dwords);
            Common::CopyGuest(now.data(), ib, now.size() * sizeof(u32));
            size_t first_diff = dwords;
            for (size_t i = 0; i < dwords; ++i) {
                if (now[i] != before[i]) {
                    first_diff = i;
                    break;
                }
            }
            std::array<u32, 7> c{};
            Common::CopyGuest(c.data(), reinterpret_cast<const void*>(base), sizeof(c));
            const bool constants_sane =
                c[2] != 0 && std::ranges::all_of(c, [](u32 x) { return x <= 64_KB; });
            timeline += fmt::format(" | +{} ms: ib {}, constants {}", ms,
                                    first_diff == dwords
                                        ? std::string("same")
                                        : fmt::format("changed from dword {}", first_diff),
                                    constants_sane ? "sane" : "garbage");
        }
        const auto bases_after = TessBasesInIb(ib, dwords);
        const auto list = [](const std::vector<VAddr>& v) {
            std::string out;
            for (size_t i = 0; i < std::min<size_t>(v.size(), 8); ++i) {
                out += fmt::format(" {:#x}", v[i]);
            }
            return out + (v.size() > 8 ? fmt::format(" (+{})", v.size() - 8) : "");
        };
        LOG_WARNING(Render_Vulkan,
                    "DIAG-063: {} draw {} (constants {:#x}) in indirect buffer {:#x} ({} "
                    "dwords){}; constant V#s in it at decoding:{}; 30 ms later:{}",
                    sane ? "sane" : "garbage", n, base, reinterpret_cast<VAddr>(ib), dwords,
                    timeline, list(bases_before), list(bases_after));
    }).detach();
}
#endif

inline bool SaneTessConstants(const Shader::Info& hull, const AmdGpu::Liverpool* liverpool,
                              bool read_ahead) {
    static const bool check = Common::PerfFeatureEnabled(82);
    if (!check || hull.tess_consts_dword_offset < 0) {
        return true;
    }
    const auto buf = hull.ReadUdReg<AmdGpu::Buffer>(static_cast<u32>(hull.tess_consts_ptr_base),
                                                    static_cast<u32>(hull.tess_consts_dword_offset));
    const VAddr base = buf.base_address;
    Shader::TessellationDataConstantBuffer c{};
#ifdef RYTY_GPU
    if (base == 0 || !Core::RytyMemory::IsGuestReadable(base, sizeof(c))) {
        return false;
    }
#endif
    constexpr u32 Lds = 64_KB;
    const auto is_sane = [&] {
        return c.ls_stride <= Lds && c.hs_cp_stride <= Lds && c.num_patches != 0 &&
               c.num_patches <= Lds && c.hs_output_base <= Lds && c.patch_const_size <= Lds &&
               c.patch_const_base <= Lds && c.patch_output_size <= Lds;
    };
    Common::CopyGuest(&c, reinterpret_cast<const void*>(base), sizeof(c));
    const bool sane = is_sane();
#ifndef NDEBUG
    if (DrawPreparationEnabled(4)) {
        // DIAG-060: sane and garbage constants per hull program, every 5 s.
        static thread_local std::unordered_map<u64, std::pair<u32, u32>> per_hull;
        static thread_local u32 garbage_drawn{};
        static thread_local u32 garbage_read_ahead{};
        if (!sane) {
            ++(read_ahead ? garbage_read_ahead : garbage_drawn);
        }
        static thread_local auto last = std::chrono::steady_clock::now();
        auto& [good, bad] = per_hull[hull.pgm_hash];
        ++(sane ? good : bad);
        if (PollPreparationDiagnostics())
        if (const auto now = std::chrono::steady_clock::now(); now - last >= std::chrono::seconds{5}) {
            last = now;
            std::string line;
            for (const auto& [hash, counts] : per_hull) {
                if (counts.second != 0) {
                    line += fmt::format(" {:#x}={}/{}", hash, counts.first, counts.second);
                }
            }
            if (!line.empty()) {
                LOG_WARNING(Render_Vulkan,
                            "DIAG-060: hulls with garbage constants (sane/garbage):{}; decoding "
                            "submission {} of {}; garbage in {} draws, {} read-ahead states",
                            line, liverpool ? liverpool->DecodingSubmit() : 0,
                            liverpool ? liverpool->SubmittedCount() : 0, garbage_drawn,
                            garbage_read_ahead);
                garbage_drawn = 0;
                garbage_read_ahead = 0;
            }
            per_hull.clear();
        }
    }
    else {
        // DIAG-060: sane and garbage constants per hull program, every 5 s.
        static std::mutex stats_mutex;
        static std::unordered_map<u64, std::pair<u32, u32>> per_hull;
        static u32 garbage_drawn{};
        static u32 garbage_read_ahead{};
        if (!sane) {
            ++(read_ahead ? garbage_read_ahead : garbage_drawn);
        }
        static auto last = std::chrono::steady_clock::now();
        std::scoped_lock lk{stats_mutex};
        auto& [good, bad] = per_hull[hull.pgm_hash];
        ++(sane ? good : bad);
        if (PollPreparationDiagnostics())
        if (const auto now = std::chrono::steady_clock::now(); now - last >= std::chrono::seconds{5}) {
            last = now;
            std::string line;
            for (const auto& [hash, counts] : per_hull) {
                if (counts.second != 0) {
                    line += fmt::format(" {:#x}={}/{}", hash, counts.first, counts.second);
                }
            }
            if (!line.empty()) {
                LOG_WARNING(Render_Vulkan,
                            "DIAG-060: hulls with garbage constants (sane/garbage):{}; decoding "
                            "submission {} of {}; garbage in {} draws, {} read-ahead states",
                            line, liverpool ? liverpool->DecodingSubmit() : 0,
                            liverpool ? liverpool->SubmittedCount() : 0, garbage_drawn,
                            garbage_read_ahead);
                garbage_drawn = 0;
                garbage_read_ahead = 0;
            }
            per_hull.clear();
        }
    }
#ifdef RYTY_GPU
    if (sane && !read_ahead) {
        // DIAG-067: who writes these constants next, and when (SHADGT_WATCH_TESS=<ms>).
        static const u32 watch_ms = [] {
            const char* env = Common::DiagEnv("SHADGT_WATCH_TESS");
            return env ? static_cast<u32>(std::strtoul(env, nullptr, 10)) : 0u;
        }();
        static auto next_watch = std::chrono::steady_clock::now();
        if (watch_ms != 0 && std::chrono::steady_clock::now() >= next_watch) {
            next_watch = std::chrono::steady_clock::now() + std::chrono::milliseconds{watch_ms + 50};
            RytyWatchWrites(base, watch_ms,
                            fmt::format("tessellation constants of hs {:#x} decoded in submission "
                                        "{}; {}",
                                        hull.pgm_hash, liverpool ? liverpool->DecodingSubmit() : 0,
                                        AmdGpu::Liverpool::DescribeEops()));
        }
    }
#endif
    if (sane) {
        // DIAG-059: what sane constants and their V#s look like, to compare with garbage ones.
        static std::atomic<u32> sane_logged{};
        static thread_local u32 thread_sane_logged{};
        const u32 n = DrawPreparationEnabled(8) ? ++thread_sane_logged : ++sane_logged;
        if (n <= (DrawPreparationEnabled(8) ? 4u : 40u) || n % 5000 == 0) {
            if (n % 5000 == 0 && std::getenv("SHADGT_TESS_SUBMIT_CHECK")) {
                WatchIbAfterDecode(n, true, base);
            }
            const auto dump = liverpool ? liverpool->FindRecentConstDump(base, sizeof(c))
                                        : std::nullopt;
            const auto rec = AmdGpu::Liverpool::FindTessSubmit(base);
            LOG_WARNING(Render_Vulkan, "DIAG-059: sane constants {}: {}; DIAG-061: {} at "
                                       "submission {}, decoding {} of {}; DIAG-066: {}",
                        n,
                        dump ? fmt::format("CE dump {} of {}", dump->sequence,
                                           liverpool->ConstDumpSequence())
                             : std::string("not from a recent CE dump"),
                        rec ? (rec->sane ? "sane" : "garbage") : "unseen", rec ? rec->submit : 0,
                        liverpool ? liverpool->DecodingSubmit() : 0,
                        liverpool ? liverpool->SubmittedCount() : 0,
                        AmdGpu::Liverpool::DescribeEops());
            LOG_WARNING(Render_Vulkan,
                        "DIAG-059: sane tessellation constants {} of hs {:#x} at {:#x}: ls stride "
                        "{:#x}, cp stride {:#x}, patches {:#x}, output base {:#x}, patch output "
                        "size {:#x}; V# {:08x} {:08x} {:08x} {:08x}",
                        n, hull.pgm_hash, base, c.ls_stride, c.hs_cp_stride, c.num_patches,
                        c.hs_output_base, c.patch_output_size,
                        reinterpret_cast<const u32*>(&buf)[0], reinterpret_cast<const u32*>(&buf)[1],
                        reinterpret_cast<const u32*>(&buf)[2], reinterpret_cast<const u32*>(&buf)[3]);
        }
    }
    if (!sane) {
        static std::atomic<u32> logged{};
        if (const u32 n = ++logged; n <= 60 || n % 100 == 0) {
            if (n <= 40 && std::getenv("SHADGT_TESS_SUBMIT_CHECK")) {
                WatchIbAfterDecode(n, false, base);
            }
            auto* rasterizer = Core::Memory::Instance()->GetRasterizer();
            const bool gpu_written =
                rasterizer && rasterizer->GetBufferCache().IsRegionGpuModified(base, sizeof(c));
            // Where the V# itself was read: a table in memory the user data points to, or the
            // user data registers.
            VAddr table = 0;
            if (u32(hull.tess_consts_ptr_base) != Shader::IR::NumScalarRegs &&
                u32(hull.tess_consts_ptr_base) + 1 < hull.user_data.size()) {
                std::memcpy(&table, &hull.user_data[u32(hull.tess_consts_ptr_base)], sizeof(table));
                table &= 0xFFFFFFFFFFFFULL;
                table += u64(hull.tess_consts_dword_offset) * 4;
            }
            const bool table_gpu_written =
                rasterizer && table != 0 &&
                rasterizer->GetBufferCache().IsRegionGpuModified(table, 16);
            const auto dump = liverpool ? liverpool->FindRecentConstDump(base, sizeof(c))
                                        : std::nullopt;
            LOG_WARNING(Render_Vulkan,
                        "FIX-058: constants of draw {}: {}", n,
                        dump ? fmt::format("CE dump {} of {} (ce {} de {}) at {:#x}+{:#x}",
                                           dump->sequence, liverpool->ConstDumpSequence(),
                                           dump->ce_count, dump->de_count, dump->address,
                                           dump->size)
                             : std::string("not from a recent CE dump"));
            if (liverpool) {
                // DIAG-061: the same constants when the game submitted the draw.
                const s64 now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::steady_clock::now().time_since_epoch())
                                    .count();
                const auto cmd = liverpool->FindRecentCmdBuffer(base, sizeof(c));
                const auto rec = AmdGpu::Liverpool::FindTessSubmit(base);
                LOG_WARNING(Render_Vulkan,
                            "DIAG-061: constants of draw {} {}; decoding submission {} of {}; "
                            "inside a recent command buffer: {}; DIAG-062: its indirect buffer "
                            "changed after submission: {}",
                            n,
                            rec ? fmt::format("were {} at submission {} ({:.1f} ms ago, ls stride "
                                              "{:#x}{})",
                                              rec->sane ? "sane" : "garbage", rec->submit,
                                              (now - rec->time_ns) / 1e6, rec->ls_stride,
                                              rec->in_cmd_buffer ? ", in its command buffer" : "")
                                : std::string("were not seen at any submission"),
                            liverpool->DecodingSubmit(), liverpool->SubmittedCount(),
                            cmd ? fmt::format("yes ({} of {})", cmd->sequence,
                                              liverpool->CmdBufferSequence())
                                : std::string("no"),
                            AmdGpu::Liverpool::CurrentIbChangedSinceSubmit());
            }
            // DIAG-065: the renderer's own recent writes over the constants (readbacks, fault
            // flushes, CP writes), newest last.
            LOG_WARNING(Render_Vulkan, "DIAG-065: emulator writes over the constants of draw {}:{}",
                        n, Core::Memory::Instance()->DescribeBackingWrites(base, 0));
            LOG_WARNING(Render_Vulkan, "DIAG-066: draw {} decoded in submission {} of {}; {}", n,
                        liverpool ? liverpool->DecodingSubmit() : 0,
                        liverpool ? liverpool->SubmittedCount() : 0,
                        AmdGpu::Liverpool::DescribeEops());
            LOG_WARNING(Render_Vulkan,
                        "FIX-058: V# of draw {} read from {} {:#x} (GPU-written: {}); user data "
                        "regs {} (ptr base {}, dword {})",
                        n, table ? "memory" : "user data", table, table_gpu_written,
                        hull.user_data.size(), u32(hull.tess_consts_ptr_base),
                        hull.tess_consts_dword_offset);
            LOG_WARNING(Render_Vulkan,
                        "FIX-058: skipping tessellated {} {} of hs {:#x}: constants at {:#x} "
                        "are garbage (ls stride {:#x}, cp stride {:#x}, patches {:#x}, output "
                        "base {:#x}, patch output size {:#x}); GPU-written: {}; V# {:08x} "
                        "{:08x} {:08x} {:08x}",
                        read_ahead ? "read-ahead state" : "draw", n, hull.pgm_hash, base,
                        c.ls_stride, c.hs_cp_stride, c.num_patches,
                        c.hs_output_base, c.patch_output_size, gpu_written,
                        reinterpret_cast<const u32*>(&buf)[0], reinterpret_cast<const u32*>(&buf)[1],
                        reinterpret_cast<const u32*>(&buf)[2], reinterpret_cast<const u32*>(&buf)[3]);
        }
    }
#elif defined(SHADGT_DIAGNOSTICS) // PERF-SGT-356: not in Release
    if (!sane) {
        static std::atomic<u32> logged{};
        if (const u32 n = ++logged; n <= 60 || n % 100 == 0) {
            LOG_WARNING(Render_Vulkan, "FIX-058: skipping tessellated {} of hs {:#x}: invalid constants at {:#x}",
                        read_ahead ? "read-ahead state" : "draw", hull.pgm_hash, base);
        }
    }
#endif
    return sane;
}

// PERF-GT7-115: the command thread's waits for hull shader translations, in windows of 33 ms. A
// hull shader writes its tessellation factors, so SHD-005 never skips its draw: a cold GT7 Monza
// race start waited 1.5 s for 211-233 of them, one after another (first frames 500-900 ms). Past
// the budget the tessellated draw is skipped and comes back once its translation is done (one or
// two frames); its factor writes are only read by the draw itself.
// SHADGT_HS_WAIT_BUDGET_MS=<ms> (8, as shadgt7's PERF-GT7-115 since PERF-419-GTS), 0: waits as
// before.
inline std::chrono::milliseconds HsWaitBudget() {
    static const std::chrono::milliseconds budget = [] {
        const char* env = std::getenv("SHADGT_HS_WAIT_BUDGET_MS");
        return std::chrono::milliseconds{env && *env ? std::strtol(env, nullptr, 0) : 8};
    }();
    return budget;
}
struct HsWaitWindow {
    std::chrono::steady_clock::time_point start{};
    std::chrono::steady_clock::duration used{};
    u64 skipped = 0;
};
inline HsWaitWindow& HsWindow() {
    static thread_local HsWaitWindow window;
    const auto now = std::chrono::steady_clock::now();
    if (now - window.start > std::chrono::milliseconds{33}) {
        window.start = now;
        window.used = {};
    }
    return window;
}

// FIX-GTS-468: how many precompiled pipelines no draw used stay built after the precompile
// (SHADGT_PRECOMPILE_KEEP; the most recently used ones, as the precompile builds those first).
// PERF-SGT-040: 2048 by default (1024 before), so fewer of a session's pipelines are released and
// rebuilt from the driver's cache when a draw needs them again.
inline u64 PrecompileKeep() {
    static const u64 keep = [] {
        const char* env = std::getenv("SHADGT_PRECOMPILE_KEEP");
        if (!env || !*env) return u64{2048};
        const long long value = std::strtoll(env, nullptr, 10);
        return value < 0 ? ~u64{0} : u64(value);
    }();
    return keep;
}
} // namespace Vulkan
