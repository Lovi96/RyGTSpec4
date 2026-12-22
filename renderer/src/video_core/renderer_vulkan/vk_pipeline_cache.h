// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
#include "video_core/renderer_vulkan/shader_fix_scan_cache.h"

#include <atomic>
#include <cstdlib>
#include <immintrin.h>
#include <shared_mutex>
#include <thread>

#include "common/spin_mutex.h"
#include "common/fetch_code_snapshot.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include "video_core/renderer_vulkan/guarded_shader_snapshot.h"
#include "video_core/renderer_vulkan/read_ahead_retry_queue.h"
#include "video_core/renderer_vulkan/translation_retry.h"
#include <filesystem>
#include <functional>
#include <future>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <tsl/robin_map.h>
#include <tsl/robin_set.h>
#include "common/fast_hash.h"
#include "ryty_gpu/native/poll_stride.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/recompiler.h"
#include "shader_recompiler/specialization.h"
#include "video_core/renderer_vulkan/build_queue.h"
#include "video_core/renderer_vulkan/vk_compute_pipeline.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_resource_pool.h"
#include "video_core/renderer_vulkan/vk_shader_program.h"
#include "vulkan/vulkan.hpp"

template <>
struct std::hash<vk::ShaderModule> {
    std::size_t operator()(const vk::ShaderModule& module) const noexcept {
        return std::hash<size_t>{}(reinterpret_cast<size_t>((VkShaderModule)module));
    }
};

namespace AmdGpu {
struct Liverpool;
union Regs;
} // namespace AmdGpu

namespace Serialization {
struct Archive;
}

namespace Shader {
struct Info;
}

namespace Storage {
class DataBase;
}

namespace Vulkan {
/// FIX-GTS-361: counts guest unmaps (Rasterizer::UnmapMemory), so addresses checked as mapped
/// before one are checked again.
inline std::atomic<u64> g_guest_unmaps{0};
#ifndef NDEBUG
class ReadAheadKeyTrace;
#endif
bool SaveDriverCacheAtExit();

/// FIX-227: the hull shader LDS emulation mode for the current draw (0: off).
u32 TessLdsEmulation(const AmdGpu::Regs& regs);
class Instance;
/// DIAG-GTS-459: the hull shaders' LDS read counters (64 slots of reads, reads outside the patch).
u32* DiagLdsReadCounters();
u64 DiagLdsReadCountersAddress(const Instance& instance);


class Instance;
class Scheduler;
class ShaderCache;

/// DIAG-030: shaders whose inputs are logged (GT Sport's grass compute shaders by default, or
/// the comma-separated hashes in SHADGT_WATCH_SHADERS).
bool IsWatchedShader(u64 hash);

struct DrawIndirectParams {
    u16 vertex_sgpr_offset;
    u32 instance_sgpr_offset;
    /// PERF-028: draw a quad list through the tessellation helpers instead of as triangles
    /// (indirect draws, or indices the command thread cannot read).
    bool tessellate_quads{};
    /// FIX-192: an indirect draw, whose vertex and instance ids the shader unbiases.
    bool is_indirect{};
};

/// PERF-098: progress of building the stored pipelines (the precompile shown over the splash).
struct PrecompileProgress {
    u64 total;   ///< stored pipelines found
    u64 done;    ///< built, already present or unusable
    bool active; ///< still going
};
PrecompileProgress GetPrecompileProgress();
/// FEAT-GTS-469: progress of the manifest pre-translation (PERF-GT7-117), which runs in the
/// background while the game does (records looked at of the manifest's records).
PrecompileProgress GetPretranslateProgress();
/// FEAT-SGT-118: progress of the splash's compute builds (SHADGT_PRECOMPILE_COMPUTE=1), made once
/// the pre-translation's translations are.
PrecompileProgress GetComputeAheadProgress();
/// PERF-102: the game waits on the splash screen for the precompile.
bool PrecompileHoldsGame();
/// PERF-103: the game runs in slow motion while pipelines it needs are compiled.
bool CompileSlowMotion();
/// FIX-104: pipeline creations in progress.
u32 PipelineBuildsRunning();
/// Active shader translation or driver pipeline compilation, independent of guest-clock holds.
bool CompilationInProgress();

/// NAT-031: the pipeline cache's lookup lock. The command and recorder threads take it
/// exclusively (as before); game job threads looking pipelines up take it shared, and step aside
/// while one of the threads above waits for it.
///
/// PERF-SGT-030 (SHADGT_LOOKUP_SPIN=0: as before): both sides spin a little before they sleep.
/// With prepared draws on in GT7, the prepare workers' shared holds made the command thread block
/// on this lock about 7,600 times a second (3.6 us on average) and wait about as long again to
/// run once woken; the workers spent a tenth of their time in yield. A hold is a few
/// microseconds, so a bounded spin (about 20 us) takes the lock without the sleep and the wake.
///
/// FEAT-SGT-079 (free49, SHADGT_LOOKUP_SLOTS=1; off by default): a shared hold no longer writes the one
/// shared_mutex word every reader writes (the recorders' lookups, a write to one line per lookup from each
/// of them). A reader counts itself in its thread's slot (16 slots, a line each; threads past 16 share a
/// slot's counter) and looks at `write_held`; a writer takes `mutex` (writers only, in this mode), raises
/// `write_held`, then waits for every slot to be 0. Both sides seq_cst: one of them always sees the other.
/// Readers still step aside while a writer waits, as before.
class LookupLock {
public:
    void lock() {
        writers_waiting.fetch_add(1, std::memory_order_acq_rel);
        if (!SpinFor([this] { return mutex.try_lock(); })) {
            mutex.lock();
        }
        if (SlotsOn()) {
            write_held.store(true, std::memory_order_seq_cst);
            for (u32 turn = 0; !SlotsEmpty(); ++turn) {
                if (turn < 1536) {
                    _mm_pause();
                } else {
                    std::this_thread::yield();
                }
            }
        }
        writers_waiting.fetch_sub(1, std::memory_order_acq_rel);
    }
    bool try_lock() {
        if (!mutex.try_lock()) {
            return false;
        }
        if (SlotsOn()) {
            write_held.store(true, std::memory_order_seq_cst);
            if (!SlotsEmpty()) {
                write_held.store(false, std::memory_order_seq_cst);
                mutex.unlock();
                return false;
            }
        }
        return true;
    }
    void unlock() {
        if (SlotsOn()) {
            write_held.store(false, std::memory_order_seq_cst);
        }
        mutex.unlock();
    }
    void lock_shared() {
        if (SlotsOn()) {
            LockSharedSlot();
            return;
        }
        for (;;) {
            if (writers_waiting.load(std::memory_order_acquire) != 0 &&
                !SpinFor([this] {
                    return writers_waiting.load(std::memory_order_acquire) == 0;
                })) {
                std::this_thread::yield();
                continue;
            }
            if (SpinFor([this] { return mutex.try_lock_shared(); })) {
                return;
            }
            if (writers_waiting.load(std::memory_order_acquire) == 0) {
                mutex.lock_shared();
                return;
            }
        }
    }
    void unlock_shared() {
        if (SlotsOn()) {
            slots[MySlot()].n.fetch_sub(1, std::memory_order_release);
            return;
        }
        mutex.unlock_shared();
    }
    static bool SlotsOn() {
        static const bool on = [] {
            const char* env = std::getenv("SHADGT_LOOKUP_SLOTS");
            return env && env[0] == '1';
        }();
        return on;
    }

private:
    static constexpr u32 kSlots = 16;
    struct alignas(64) Slot {
        std::atomic<u32> n{0};
    };
    static u32 MySlot() {
        static std::atomic<u32> next{0};
        static thread_local const u32 slot = next.fetch_add(1, std::memory_order_relaxed) % kSlots;
        return slot;
    }
    bool SlotsEmpty() const {
        for (const auto& s : slots) {
            if (s.n.load(std::memory_order_seq_cst) != 0) {
                return false;
            }
        }
        return true;
    }
    /// free49: count in this thread's slot, then look at the writer (stepping aside while one waits).
    void LockSharedSlot() {
        auto& mine = slots[MySlot()].n;
        for (;;) {
            if (writers_waiting.load(std::memory_order_acquire) != 0 &&
                !SpinFor([this] { return writers_waiting.load(std::memory_order_acquire) == 0; })) {
                std::this_thread::yield();
                continue;
            }
            mine.fetch_add(1, std::memory_order_seq_cst);
            if (!write_held.load(std::memory_order_seq_cst)) {
                return;
            }
            mine.fetch_sub(1, std::memory_order_seq_cst);
            while (write_held.load(std::memory_order_acquire)) {
                if (!SpinFor([this] { return !write_held.load(std::memory_order_acquire); })) {
                    std::this_thread::yield();
                }
            }
        }
    }

    static bool Spinning() {
        static const bool on = [] {
            const char* env = std::getenv("SHADGT_LOOKUP_SPIN");
            return !(env && env[0] == '0');
        }();
        return on;
    }
    /// Polls `done` with pauses for about 20 us (about 1,500 pauses on current x86 cores);
    /// whether it came true. Off (SHADGT_LOOKUP_SPIN=0): one poll.
    template <typename Done>
    static bool SpinFor(Done&& done) {
        if (done()) {
            return true;
        }
        if (!Spinning()) {
            return false;
        }
        for (u32 turn = 1; turn <= 1536; ++turn) {
            _mm_pause();
            if (turn % 8 == 0 && done()) {
                return true;
            }
        }
        return false;
    }

    std::shared_mutex mutex;
    std::atomic<u32> writers_waiting{0};
    std::atomic<bool> write_held{false};    ///< free49 (SLOTS): a writer holds or is draining the slots
    std::array<Slot, kSlots> slots{};       ///< free49 (SLOTS): readers by thread slot
};

class PipelineCache {
public:
    explicit PipelineCache(const Instance& instance, Scheduler& scheduler,
                           AmdGpu::Liverpool* liverpool, u32 sparse_page_shift);
    ~PipelineCache();

    void Sync();

    /// Recorder only, between draws. Retires unused pipelines after GPU completion.
    void TrimUnusedPipelines();
    std::shared_ptr<const void> KeepAlive(const GraphicsPipeline* pipeline) const;
    std::shared_ptr<const void> KeepAlive(const ComputePipeline* pipeline) const;
    void ReleaseCompletedPipelineOwners(std::vector<std::shared_ptr<const void>> owners);

    const GraphicsPipeline* GetGraphicsPipeline(const DrawIndirectParams params = {});

    struct PipelineBuild;
    /// shadgt7's FIX-198 / PERF-GT7-020 / PERF-GT7-036 interface (lookup lock held). Here a
    /// draw looked up while SetForceWait or SetWaitForShaders is set waits for its shaders and
    /// pipeline as a never-skipped draw does (shadGT's GetGraphicsPipelineUnlocked is what
    /// releases the lock during such waits), so TakeSkippedBuild and TakeShaderWait give nothing.
    void SetForceWait(bool on) {
        force_wait = on;
    }
    void SetWaitForShaders(bool on) {
        wait_for_shaders = on;
    }
    void SetShadersUnlocked(bool on) {
        shaders_unlocked = on;
    }
    std::shared_ptr<PipelineBuild> TakeSkippedBuild() {
        return std::move(skipped_build);
    }
    /// FIX-GT7-109: the function waits until `deadline` at most; false when it gave up.
    std::function<bool(std::chrono::steady_clock::time_point)> TakeShaderWait() {
        return {};
    }
    /// PERF-GT7-020 (without the lookup lock): builds the pipeline here unless a worker started
    /// it, and returns once it is built. FIX-GT7-109: with a deadline, never built here: false
    /// when no worker had it ready by then.
    bool FinishBuildUnlocked(const std::shared_ptr<PipelineBuild>& build,
                             std::chrono::steady_clock::time_point deadline =
                                 std::chrono::steady_clock::time_point::max());
    // Caller holds lock; required pipeline waits may release and reacquire it.
    const GraphicsPipeline* GetGraphicsPipelineUnlocked(const DrawIndirectParams params,
                                                        std::unique_lock<LookupLock>& lock);
    /// The pipeline of the key RefreshGraphicsKey made (built if needed).
    const GraphicsPipeline* PipelineForCurrentKey(const DrawIndirectParams params);

    /// FEAT-SGT-079 (free44, SHADGT_GC_SELECT_MEMO=1; off by default): the game-command thread's
    /// selection keeps the last key it found a pipeline for, with that pipeline's owner. A draw
    /// whose key (built as before, stages and all) is the same takes it without the map's lookups
    /// (the find, its last-use write, KeepAlive's second find). Good while graphics_epoch has not
    /// moved: it moves at every erase from the map and every pipeline put in a slot.
    static bool SelectMemoOn() {
        static const bool on = [] {
            const char* env = std::getenv("SHADGT_GC_SELECT_MEMO");
            return env && env[0] == '1';
        }();
        return on;
    }
    /// free44: set by the selection ahead on its thread while it looks up (the memo is that thread's).
    static inline thread_local bool t_select_memo = false;

    /// PERF-047: with pipelines selected on the command thread, both GPU threads look pipelines
    /// up; every GetGraphicsPipeline/GetComputePipeline call holds this lock, and so does any
    /// read of the infos below or copy of a cached info.
    // Ryty deliberately skips DLL destructors on window close. Save explicitly
    // while the renderer and Vulkan device are alive, excluding cache lookups.
    void PersistDriverCacheForExit() {
        std::unique_lock lock{lookup_mutex};
        SaveDriverCache(true);
    }

    LookupLock& LookupMutex() {
        return lookup_mutex;
    }
#ifndef NDEBUG
    // Diagnostic only: drops rather than waiting for the cache lookup lock.
    void TraceRecorderSelected(const GraphicsPipeline& pipeline, const DrawIndirectParams& params) noexcept;
#endif
    /// The infos the last GetGraphicsPipeline selected, with that draw's user data.
    const std::array<const Shader::Info*, MaxShaderStages>& SelectedInfos() const {
        return scratch_.infos;
    }

    /// PERF-GTS-501: `select_ahead` (the command thread's selection) starts a new pipeline's build
    /// and returns without waiting for it; TakeComputeDeferred then says the recorder must look
    /// it up again at the dispatch.
    const ComputePipeline* GetComputePipeline(bool select_ahead = false);
    bool TakeComputeDeferred() {
        return std::exchange(compute_deferred, false);
    }

    /// NAT-030: the pipeline already built for the draw a game job thread is reading (its
    /// registers installed with Liverpool::SetThreadDrawState), or nullptr. Nothing is
    /// translated, loaded, built or waited for, and the selection made by the threads above is
    /// left as it was. Hold LookupMutex.
    const GraphicsPipeline* LookupBuiltPipeline(const DrawIndirectParams params);
    /// PERF-415: stored pipelines are waiting to be installed (InstallPrewarmed has work), so a
    /// recorder lookup should take the full path, which does that work.
    bool PrewarmPending() const {
        return prewarm_queued.load(std::memory_order_relaxed) != 0;
    }
    /// PERF-415: draws the recorder looked up with LookupBuiltPipeline count towards the
    /// stored-shader scan cadence as GetGraphicsPipeline's do. Hold LookupMutex exclusively.
    void NoteDrawsWithoutLookup(u32 draws) {
        draws_since_scan += draws;
    }
    /// FEAT-SGT-080: changes when a selection stored for a seen draw may no longer be what the
    /// lookup would choose (a program translated again or dropped, modules reloaded).
    u64 SelectionEpoch() const {
        return selection_epoch.load(std::memory_order_acquire);
    }
    /// FEAT-SGT-080: whether the last lookup's key was made of the old renderer's translations.
    bool LastKeyUsedLegacy() const {
        return S().key_uses_legacy;
    }
    /// FEAT-SGT-080: what GetGraphicsPipeline does at every draw besides the lookup (the catch-up,
    /// the read-ahead's queued builds, stored pipelines), for draws the command thread selected
    /// from their stored selection. Takes the lookup lock.
    void SeenHousekeeping(u32 hits);
    /// FEAT-SGT-080: stage infos stored seen-draw selections read; retention keeps them in use.
    /// Pin adds (lookup lock taken); Repin replaces the whole set with the live records' infos.
    void SeenPin(std::span<const Shader::Info* const> infos);
    void SeenRepin(std::vector<const Shader::Info*> infos);
    /// NAT-030: why the last LookupBuiltPipeline found nothing.
    const char* LookupMiss() const {
        return t_last_miss;
    }
    /// NAT-032: the stage infos of this thread's last LookupBuiltPipeline (its own copies, with
    /// the draw's user data), valid until its next lookup.
    static const std::array<const Shader::Info*, MaxShaderStages>& JobInfos() {
        return *t_job_infos;
    }

    using Result = std::tuple<const Shader::Info*, vk::ShaderModule, u64>;
    Result GetProgram(Shader::HwStage hw_stage, Shader::SwStage sw_stage,
                      const Shader::ShaderParams& params, Shader::Backend::Bindings& binding);

    std::optional<vk::ShaderModule> ReplaceShader(vk::ShaderModule module,
                                                  std::span<const u32> spv_code);

    static std::string GetShaderName(Shader::HwStage stage, u64 hash,
                                     std::optional<size_t> perm = {});

    auto& GetProfile() const {
        return profile;
    }

    /// PERF-098: on the command thread while it has no commands: takes prepared stored
    /// pipelines and queues their builds (all of them as fast as the workers go while the
    /// splash screen shows).
    void IdlePrewarm(bool splash);

private:
    bool RefreshGraphicsKey();
    Result GetProgramImpl(Shader::HwStage hw_stage, Shader::SwStage sw_stage,
                          const Shader::ShaderParams& params, Shader::Backend::Bindings& binding);
    /// Registers the pipeline keys are built from: the current ones, or during read-ahead the
    /// registers at an upcoming draw (PERF-019).
    const AmdGpu::Regs& Regs() const;
    bool HasSupportedColorTargets() const;
    class PipelineBuildWorkers;
    /// PERF-019: builds the pipeline for the current key on a worker thread.
    /// PERF-109: in_order queues a nonblocking draw in the FIFO Soon tier.
    std::shared_ptr<PipelineBuild> StartPipelineBuild(bool urgent, bool in_order = false);
    /// A build of the current key, infos and modules.
    std::shared_ptr<PipelineBuild> MakePipelineBuild();
    void QueueBuild(const std::shared_ptr<PipelineBuild>& build, BuildQueue::Kind kind);
    /// Builds the pipeline unless a worker already started; returns when it is built.
    void FinishBuild(PipelineBuild& build);
    void NoteAsyncSkip(const std::shared_ptr<PipelineBuild>& build, bool again);
    void PromoteSkippedBuild(const std::shared_ptr<PipelineBuild>& build); // FIX-SGT-048
    void PromoteHudBuild(const std::shared_ptr<PipelineBuild>& build);     // FIX-SGT-279
    void PromoteTranslations(u64 hash, Shader::HwStage hw_stage, Shader::SwStage sw_stage,
                             const Shader::RuntimeInfo& runtime_info,
                             const Shader::Backend::Bindings& binding); // FIX-SGT-048
    void BuildOnScreen();
    void UpdateCatchUp(std::chrono::steady_clock::time_point now);
    /// PERF-019: starts builds for the new pipelines of the draws after the current one.
    void ReadAhead(const DrawIndirectParams params, bool restore = true);
    /// PERF-020: while new pipelines keep appearing, reads each command buffer ahead as soon as
    /// it starts, so its first new pipelines are built before their draws.
    void ReadAheadAtBufferStart();
    /// PERF-034: with the draw pipe, starts builds for the upcoming draw states the command
    /// thread queued. During a draw (`restore`), its key is computed again afterwards.
    void BuildQueuedStates(const DrawIndirectParams params, bool restore);
    /// PERF-038: claims a build nobody started, so it is never built; false if one started.
    static bool CancelBuild(PipelineBuild& build);
    /// FIX-110: in the menus draws wait for new pipelines instead of being skipped.
    static bool MenusWait();
    /// FIX-114: how long a draw may wait for its building pipeline before it is skipped.
    static std::chrono::microseconds QuickWait();
    /// FIX-SGT-036: the wait for a released pipeline's rebuild in a race (budgeted).
    static std::chrono::microseconds ReleasedRebuildWait();
    /// FIX-119: whether this draw's old-renderer (D10) pipeline is waited for.
    bool LegacyWaits() const;
    /// PB-1: SHADGT_REPLAY_TEST, see the constructor.
    void ReplayTest(const std::string& dir);
    /// PB-2: SHADGT_TEMPLATE_TEST, see the constructor.
    void TemplateTest(const std::string& dir);
    /// PB-4: SHADGT_DUMP_STORE, see the constructor.
    void DumpStore(const std::string& dir);
    /// PB-1: translates stored shader records that have no SPIR-V yet from this PC's programs.
    void RebuildFromPrograms();
    /// PERF-038: queues a stored pipeline's build behind all other builds.
    void QueueBackgroundBuild(const std::shared_ptr<PipelineBuild>& build);
    bool QueueTessellatedHeavy(const PipelineBuild& build) const; // PERF-SGT-271
    /// PERF-038: on this thread, between draws: takes stored pipelines the reader thread
    /// prepared and queues their background builds.
    void InstallPrewarmed(bool force = false);
    struct PrewarmRecord;
    bool InstallPrewarmRecord(PrewarmRecord& record);
    void PrewarmRead(std::stop_token stop);
    /// FIX-SGT-255: what a finished splash precompile built, so a later start with the same
    /// driver, store and switches builds only what is new; a new renderer alone doesn't count
    /// (PERF-SGT-307; see the .cpp).
    std::string PrecompiledFingerprint();
    void LoadPrecompiled();
    void SavePrecompiled();
    /// FIX-SGT-440: the record of the builds finished so far, written while a precompile runs.
    void PrecompiledProgressSaver(std::stop_token stop);
    bool WritePrecompiled(const std::unordered_set<std::string>& names, bool partial);
    /// FEAT-GTS-470: other GPU families' stored pipelines made this GPU's (see the .cpp).
    void ImportForeignPipelines(std::stop_token stop);
    /// FEAT-GTS-471: this GPU's stored pipelines as the manifest's recipe file (see the .cpp).
    void ExportPipelineRecipes(std::stop_token stop);
public:
    /// PERF-GTS-493: in a race, from its start countdown (GAME-006; without that hook, the whole
    /// race session), no draw and no compute dispatch waits for its pipeline; it is skipped until
    /// its build is done (draws that write memory, and some translations, still wait: see the .cpp).
    /// Waits come back during an offline pause, after the finish and in GT Sport's replays.
    static bool RaceNeverWaits();
    /// FIX-SGT-048: pipelines of skipped draws into a picture then read are built first.
    static bool SkippedReadFirst();
    /// FIX-SGT-048: while one lives on a thread, the pipeline lookups there that skip a draw move
    /// its build to the front of the queue (PromoteSkippedBuild).
    struct PromoteSkippedScope {
        PromoteSkippedScope() {
            t_promote_skipped = true;
            t_promote_stop = nullptr;
            t_promote_hash = 0;
        }
        ~PromoteSkippedScope() { t_promote_skipped = false; }
        PromoteSkippedScope(const PromoteSkippedScope&) = delete;
        PromoteSkippedScope& operator=(const PromoteSkippedScope&) = delete;
    };
    /// FIX-SGT-048: where this thread's last promoted lookup stopped (nullptr: it found its
    /// pipeline, or stopped elsewhere), and the program it stopped at.
    static const char* PromoteStop() {
        return t_promote_stop;
    }
    static u64 PromoteHash() {
        return t_promote_hash;
    }
    /// FEAT-GTS-471: a stored pipeline key file and its shaders' names (program, record SPIR-V hash).
    struct PipelineRecipe {
        std::array<std::pair<u64, u64>, MaxShaderStages> names{};
        std::vector<u8> pipeline;
    };
private:
    void ReportPrewarm(std::chrono::steady_clock::time_point now);
    /// DIAG-GT7-012 (port, Debug builds): the builds skipped draws wait for, every 2 s.
    void ReportSkippedBuilds(std::chrono::steady_clock::time_point now);
    std::chrono::steady_clock::time_point skipped_builds_reported{};
    /// PERF-034: waits while a worker builds a pipeline, starting builds for the states the
    /// command thread queues meanwhile. Compilation is owned exclusively by the workers.
    void WaitForBuild(PipelineBuild& build, const DrawIndirectParams params);
    /// Selects swizzled-alpha blend emulation for a lane-dependent blend, or reports it once.
    void RefreshSwizzledBlend(u32 cb, Shader::PsColorBuffer& color_buffer,
                              const AmdGpu::BlendControl& bc);
    bool RefreshGraphicsStages();
    bool RefreshComputeKey();

    void DumpFailedShader(std::span<const u32> code, u64 hash, Shader::HwStage stage);
    void LogRepeatedPermutation(const Program& program, size_t perm_idx, Shader::HwStage hw_stage,
                                u64 pgm_hash);
    std::unordered_set<u64> failed_shaders;
    /// FIX-043 diagnostic: hash of the SPIR-V that CompileModule produced last.
    u64 last_spv_hash{};
    void DumpShader(std::span<const u32> code, u64 hash, Shader::HwStage stage, size_t perm_idx,
                    std::string_view ext);
    std::optional<std::vector<u32>> GetShaderPatch(u64 hash, Shader::HwStage stage, size_t perm_idx,
                                                   std::string_view ext);
    vk::ShaderModule CompileModule(Shader::Info& info, Shader::RuntimeInfo& runtime_info,
                                   const std::span<const u32>& code, size_t perm_idx,
                                   Shader::Backend::Bindings& binding);
    const Shader::RuntimeInfo& BuildRuntimeInfo(Shader::HwStage stage, Shader::SwStage l_stage);
    /// shadgt7 FIX-217: pixel shaders (by code address) with a V_INTERP_MOV of a vertex's own value.
    bool ReadsVertexValues(const AmdGpu::ShaderProgram& program);
    std::mutex vertex_value_mutex;
    std::unordered_map<VAddr, bool> vertex_value_programs;
    bool IsTessEmulatedDraw() const;
    /// PERF-028: the current draw is a quad list drawn as a triangle list.
    bool QuadListAsTriangles() const;
    void RecoverAttributeFlags(Shader::Info& info, const Shader::StageSpecialization& spec,
                               const Shader::ShaderParams& params,
                               const Shader::RuntimeInfo& runtime_info, size_t perm_idx);

    [[nodiscard]] bool IsPipelineCacheDirty() const {
        return num_new_pipelines > 0;
    }

private:
    const Instance& instance;
    Scheduler& scheduler;
    AmdGpu::Liverpool* liverpool;
    DescriptorHeap desc_heap;
    vk::UniquePipelineCache pipeline_cache;
    vk::UniquePipelineLayout pipeline_layout;
    Shader::Profile profile{};
    Shader::Pools pools;
    tsl::robin_map<size_t, std::unique_ptr<Program>> program_cache;
    /// PERF-013: per program, one past the highest permutation index in the stored cache, so a
    /// permutation created at runtime never reuses (and overwrites) a stored index.
    tsl::robin_map<size_t, size_t> stored_perm_end;
    /// FIX-018: programs translated again with the else-scope fix, and the first permutation
    /// index made with it; stored permutations below it are not preloaded.
    struct RetranslatedProgram {
        size_t boundary;
        u32 fixes; ///< 1: FIX-018 else scope, 2/4: FIX-020 wave64 lane reads (v1/v2)
    };
    std::unordered_map<u64, RetranslatedProgram> else_scope_fixed;
    std::unordered_map<u64, u32> session_fix_marks;
    ShaderFixScanCache shader_fix_scans;
    tsl::robin_set<u64, Common::IdentityHash> else_scope_checked; ///< PERF-SGT-026
    std::vector<std::unique_ptr<Program>> retired_programs;
    /// FEAT-SGT-079 (free57): moved on at every change that can end a Program object's life or
    /// take it out of program_cache (retired by FIX-018, released by FIX-GTS-468 / FIX-SGT-396):
    /// a search remembered by SHADGT_GC_SAME_SKIP holds a Program pointer only while it stands.
    std::atomic<u64> program_table_gen{0};
    std::filesystem::path else_scope_fixed_path;
    void LoadElseScopeFixed();
    void SaveElseScopeFixed() const;
    /// PERF-032: stored translations are loaded when their program is first used (no startup
    /// precompile), and new ones are stored.
    bool use_stored_shaders{};
    void ListStoredPermutations(u64 pgm_hash, Program& program);
    /// PERF-038: a program's stored permutations as read from the store (any thread), and their
    /// insertion into the program (this thread).
    struct StoredListing {
        u64 pgm_hash{};
        struct Entry {
            size_t perm_idx;
            std::vector<u8> meta;
            bool has_spv;
        };
        std::vector<Entry> entries;
    };
    static StoredListing ReadStoredListing(u64 pgm_hash);
    static StoredListing ReadStoredListing(u64 pgm_hash, Storage::DataBase& store);
    void ApplyStoredListing(StoredListing&& listing, Program& program);
    vk::ShaderModule LoadStoredModule(u64 pgm_hash, size_t perm_idx);
    vk::ShaderModule LoadStoredModule(u64 pgm_hash, size_t perm_idx, Storage::DataBase& store);

    // D10: while the new renderer's own translations of a draw's shaders, or its pipeline, are
    // not built yet, the draw uses the old renderer's stored translations (its own store, read
    // only). The new ones are built in the background meanwhile, so the game neither waits nor
    // skips draws for them.
    bool LegacyFallback() const {
        return legacy_fallback;
    }
    std::optional<Result> TryLegacyProgram(Shader::HwStage hw_stage, const Shader::ShaderParams& params,
                                           const Shader::RuntimeInfo& runtime_info,
                                           Shader::Backend::Bindings& binding);
    tsl::robin_map<size_t, std::unique_ptr<Program>> legacy_programs;
    bool legacy_fallback{};
    bool force_legacy{};      ///< making the key with the old translations only
    bool fallback_nested{};
    bool fallback_miss{};     ///< a new translation was queued for the current key
    struct LegacyStats {
        u64 programs{};
        u64 draws{};
        u64 queued{};
        u64 pipelines{};
        u64 no_legacy{};
        u64 fallback_ok{};
        u64 fallback_unbuilt{};
        u64 fallback_none{};
        std::chrono::steady_clock::time_point since{};
    } legacy_stats;
    void ReportLegacy();
    tsl::robin_map<ComputePipelineKey, std::shared_ptr<ComputePipeline>> compute_pipelines;
    /// PERF-GTS-493: compute pipelines building on a worker while their dispatches are skipped.
    struct PendingCompute {
        std::future<std::unique_ptr<ComputePipeline>> done;
        std::function<ComputePipeline::SerializationSupport()> sdata;
        std::function<std::chrono::steady_clock::time_point()> built; ///< when the worker ended
        std::chrono::steady_clock::time_point start;
        u64 skipped = 0;
    };
    tsl::robin_map<ComputePipelineKey, PendingCompute> pending_computes;
    bool compute_deferred{}; ///< PERF-GTS-501, see GetComputePipeline
    /// PERF-GTS-493: the end-of-race report's state (under the lookup lock).
    struct RaceReport {
        bool in_race = false;
        bool running = false;
        std::chrono::steady_clock::time_point last{};
    } race_report;
    void ReportRaceMissing(std::chrono::steady_clock::time_point now);
    tsl::robin_map<GraphicsPipelineKey, std::shared_ptr<GraphicsPipeline>> graphics_pipelines;
    /// FEAT-SGT-079 (free44): moved at every erase from graphics_pipelines and every pipeline put in
    /// a slot (under the exclusive lookup lock); the selection memo is good while it stands still.
    u64 graphics_epoch = 0;
    /// free44: the selection memo (its thread's own; t_select_memo).
    struct SelectMemo {
        GraphicsPipelineKey key{};
        std::shared_ptr<GraphicsPipeline> pipeline;
        u64 epoch = ~u64{0};
        std::chrono::steady_clock::time_point stamped{};
    };
    static thread_local SelectMemo t_memo; // defined in vk_pipeline_cache_lookup.cpp
    const GraphicsPipeline* PipelineForKeyFull(const DrawIndirectParams params);
    /// PERF-SGT-026: written for every draw's pipeline.
    tsl::robin_map<const Pipeline*, std::chrono::steady_clock::time_point, Common::PointerHash>
        pipeline_last_use;
    std::chrono::steady_clock::time_point retention_now{std::chrono::steady_clock::now()};
    std::chrono::steady_clock::time_point retention_last_scan{};
    /// NAT-031: what a key is computed in. The command and recorder threads use the cache's own
    /// (scratch_, under the exclusive lock); a game job thread looking a pipeline up uses its
    /// own (under the shared lock), so job threads look pipelines up at the same time.
    struct KeyScratch {
        std::array<Shader::RuntimeInfo, MaxShaderStages> runtime_infos{};
        std::array<const Shader::Info*, MaxShaderStages> infos{};
        std::array<vk::ShaderModule, MaxShaderStages> modules{};
        Shader::Gcn::FetchShaderData* fetch_shader{};
        GraphicsPipelineKey graphics_key{};
        DrawIndirectParams draw_indirect_params{};
        bool stage_deferred{};
        bool legacy_failed{};   ///< a stage had none
        bool key_uses_legacy{}; ///< the current key has a stage with an old translation
        const char* lookup_miss{}; ///< NAT-030: why a job thread's lookup found nothing
        /// FEAT-SGT-079 (free57, SHADGT_GC_SAME_SKIP=1): each stage's last search that matched, by
        /// software stage and read-ahead or not: the program, its permutation count and the one
        /// found, the program table's generation and the runtime info it was made with.
        struct LastSearch {
            bool valid{};
            u64 hash{};
            Program* program{};
            size_t modules{};
            size_t perm{};
            u64 table{};
            Shader::RuntimeInfo runtime_info{};
        };
        std::array<std::array<LastSearch, 2>, MaxShaderStages> last_search{};
    };
    KeyScratch scratch_;
    static inline thread_local KeyScratch* t_scratch = nullptr;
    /// NAT-030: this thread is a game job thread looking a pipeline up (LookupBuiltPipeline).
    static inline thread_local bool t_lookup_only = false;
    static inline thread_local bool t_promote_skipped = false; ///< FIX-SGT-048
    static inline thread_local const char* t_promote_stop = nullptr; ///< FIX-SGT-048
    static inline thread_local u64 t_promote_hash = 0;               ///< FIX-SGT-048
    static inline thread_local const char* t_last_miss = nullptr; ///< of this thread's last lookup
    static inline thread_local const std::array<const Shader::Info*, MaxShaderStages>* t_job_infos =
        nullptr;
    KeyScratch& S() {
        return t_scratch ? *t_scratch : scratch_;
    }
    const KeyScratch& S() const {
        return t_scratch ? *t_scratch : scratch_;
    }
    /// NAT-031: the info a job thread's lookup matches in: its own copy of a cached one (the
    /// threads above write the draw's user data into the cached ones).
    Shader::Info& MatchInfo(const Shader::Info& cached);
    /// NAT-031: GetProgram for a game job thread's lookup (read-only).
    Result GetProgramForJob(Shader::HwStage hw_stage, const Shader::ShaderParams& params,
                            const Shader::RuntimeInfo& runtime_info,
                            Shader::Backend::Bindings& binding);
    ComputePipelineKey compute_key{};
    u32 num_new_pipelines{}; // new pipelines added to the cache since the game start

    // The driver's VkPipelineCache, kept on disk so cached pipelines are not recompiled by the
    // driver on every launch.
    void CreateDriverCache();
    void ChooseCacheFilesBySize(const std::filesystem::path& full); // FIX-SGT-192
    void SaveDriverCache(bool wait);
    void MaybeSaveDriverCache();
    /// PERF-GT7-108: the compile pack's start-up compile (SHADGT_COMPILE_PACK=1, with shader
    /// objects only, off by default since FIX-GTS-366 / FIX-GT7-147), on its own thread.
    void CompilePackShaders(std::stop_token stop);
    std::jthread compile_pack_thread;
    /// PERF-GT7-111: SHADGT_MANIFEST_VERIFY=1 translates every manifest record again at start and
    /// compares SPIR-V. PERF-GT7-117: SHADGT_MANIFEST_PRETRANSLATE=1 stores the records of programs
    /// the shader store does not have. Both off by default; joined with the cache.
    void VerifyManifest(std::stop_token stop);
    void PretranslateManifest(std::stop_token stop);
    std::jthread verify_thread;
    std::jthread pretranslate_thread;
    /// PERF-GT7-108: the compile pack's thread asks the GPU thread for a save (the writer thread
    /// is the GPU thread's to join and replace).
    std::atomic<bool> driver_cache_save_requested{};
    std::filesystem::path driver_cache_path;
    static std::filesystem::path WarmComputeDir();
    void WarmComputePipelines(std::stop_token stop);
    std::jthread warm_compute_thread;
    u32 pipelines_at_driver_save{};
    std::chrono::steady_clock::time_point driver_cache_saved_at{};
    std::atomic<bool> driver_cache_writing{}; // PERF-036
    std::jthread driver_cache_writer;

    std::unordered_set<u64> logged_swizzled_blends;

    // Only if Config::collectShadersForDebug()
    tsl::robin_map<vk::ShaderModule,
                   std::vector<std::variant<GraphicsPipelineKey, ComputePipelineKey>>>
        module_related_pipelines;

    // PERF-019: pipelines being built ahead of their draws.
    const AmdGpu::Regs* regs_override{};
    u32 draws_since_scan{};
    std::atomic<u64> selection_epoch{}; ///< FEAT-SGT-080
    std::unordered_set<const Shader::Info*> seen_pins; ///< FEAT-SGT-080 (lookup lock)
    std::chrono::steady_clock::time_point last_pipeline_miss{};
    /// PERF-021: register states already evaluated by the read-ahead, so reading the same
    /// commands again (every command buffer start re-reads what follows) costs only a hash.
    std::unordered_set<u64> read_ahead_states;
    struct ReadAheadStats {
        u32 scans{};
        u32 draws{};
        u32 evaluated{};
        u32 started{};
        double ms{};
        std::chrono::steady_clock::time_point since{};
    } read_ahead_stats;
    u32 last_scan_draws{};
    // PERF-034: the registers of the queued draw state being evaluated.
    std::unique_ptr<AmdGpu::Regs> queued_state_regs;
    struct BlockedAheadState {
        struct Stage {
            GuardedShaderSnapshot program;
            std::vector<u32> flat;
        };
        std::vector<u32> ranges;
        std::array<std::optional<Stage>, 6> stages;
        size_t bytes{};
        std::chrono::steady_clock::time_point first;
        std::chrono::steady_clock::time_point next;
    };
    ReadAheadRetryQueue<BlockedAheadState> blocked_ahead_states;
    const BlockedAheadState* retry_ahead_inputs{}; // lookup mutex held
    bool CaptureBlockedAheadInputs(const AmdGpu::Regs& regs, BlockedAheadState& state);
    bool DirectOnlyRetryProgram(u64 hash) const;
    bool read_ahead_blocked{}; // lookup mutex held
#ifndef NDEBUG
    ReadAheadKeyTrace* KeyTrace() noexcept;
    void ReportKeyTrace() noexcept;
    std::unique_ptr<ReadAheadKeyTrace> read_ahead_key_trace;
    bool read_ahead_key_trace_initialized{};
    std::atomic<u64> read_ahead_key_trace_dropped{};
#endif
    struct QueuedStateStats {
        u32 evaluated{};
        u32 started{};
        u32 waits{};
        double wait_ms{};
        double ms{};
        std::chrono::steady_clock::time_point since{};
#ifndef NDEBUG
        u32 retry_retained{};
        u32 retry_unproven{};
        u32 new_shader_deferred{};
#endif
    } queued_state_stats;
    std::mutex on_screen_mutex;
    std::vector<std::shared_ptr<PipelineBuild>> on_screen;
    std::atomic<u64> catch_up_skips{};
    std::mutex catch_up_mutex;
    struct CatchUpState {
        std::chrono::steady_clock::time_point window{}, pace_window{};
        u64 frames{}, us{};
        u32 calm{}, fast{}, pace_limit{};
        bool on{}, stepped_back{};
        // FIX-GT7-109/120: the in-play measure behind g_game_in_play.
        std::chrono::steady_clock::time_point play_window{};
        u64 play_frames{}, play_us{}, play_draws{};
        bool in_play{};
        std::chrono::steady_clock::time_point stall_since{}; ///< FIX-GTS-519
        bool backlog{}; ///< FIX-GT7-106 (port)
        std::chrono::steady_clock::time_point backlog_checked{};
    } catch_up;
    tsl::robin_map<GraphicsPipelineKey, std::shared_ptr<PipelineBuild>> pending_builds;
    std::chrono::steady_clock::time_point stale_ahead_checked{};
    // PERF-SGT-337: GetGraphicsPipeline's two clock reads, on one draw in a stride.
    Native::PollStride catch_up_poll{Native::ClockPollDraws()};
    Native::PollStride stale_ahead_poll{Native::ClockPollDraws()};
    // PERF-038: stored pipelines built in the background (opt-in, SHADGT_PREWARM=1).
    bool prewarm_enabled{};
    std::mutex prewarm_mutex;
    std::condition_variable_any prewarm_cv;
    std::deque<std::unique_ptr<PrewarmRecord>> prewarm_records;
    std::atomic<size_t> prewarm_queued{};
    std::atomic<u64> prewarm_built{};
    std::atomic<u64> prewarm_read{};
    std::atomic<u64> prewarm_total{};
    std::atomic<bool> prewarm_reader_done{};
    /// FIX-SGT-255: stored pipeline names (g_<hash>) a finished precompile built, from the
    /// record file and this start's reader; written once this start's precompile is done.
    std::mutex precompiled_mutex;
    std::unordered_set<std::string> precompiled;
    bool precompiled_on{};       // the record is used and written this start
    bool precompiled_save{};     // this start's reader read every stored pipeline it listed
    std::atomic<bool> precompiled_saved{};
    /// FIX-SGT-440: names whose build finished (or an earlier record named), not yet taken by
    /// PrecompiledProgressSaver (precompiled_mutex); set once LoadPrecompiled has run.
    std::vector<std::string> precompiled_built;
    std::atomic<bool> precompiled_loaded{};
    std::filesystem::path precompiled_path; // this store's and fingerprint's record (LoadPrecompiled)
    std::string precompiled_fingerprint;
    std::mutex precompiled_write_mutex;
    std::jthread precompiled_saver;
    /// FIX-GTS-468: stored pipelines the workers finished building. The command thread moves
    /// them from pending_builds into graphics_pipelines (AdoptPrewarmed), where the retention
    /// trim can release the ones no draw uses; left in pending_builds they were never released.
    std::mutex prewarm_finished_mutex;
    std::vector<std::weak_ptr<PipelineBuild>> prewarm_finished;
    std::atomic<bool> prewarm_finished_any{};
    /// FIX-GTS-468: adopted stored pipelines no draw has used yet. The first draw that uses
    /// one stores its key again, as a draw taking it from pending_builds did (PERF-038).
    /// `order` is the adoption order (about most recently used first): once the precompile is
    /// done, those past SHADGT_PRECOMPILE_KEEP are released (RetireUnclaimedPrewarm).
    struct PrewarmUnclaimed {
        GraphicsPipeline::SerializationSupport sdata;
        u64 order{};
    };
    tsl::robin_map<GraphicsPipelineKey, PrewarmUnclaimed> prewarm_unclaimed;
    /// FIX-GTS-498: keys of graphics pipelines this session built and then released (the
    /// precompile's, or the retention trim's). A draw that needs one again waits for its rebuild,
    /// a driver-cache hit, instead of being skipped like a pipeline never built.
    tsl::robin_map<GraphicsPipelineKey, u8> released_graphics;
    void NoteReleased(const GraphicsPipelineKey& key);
    u64 prewarm_adopted{};
    u64 prewarm_installed{}; ///< FEAT-GTS-470: precompile builds queued, in install order
    bool PrecompileLibrariesOnly() const;
    u64 prewarm_dropped{};
    bool prewarm_settle_dirty{};
    std::vector<GraphicsPipelineKey> prewarm_settle_queue;
    u64 prewarm_settled{};
    void AdoptPrewarmed();
    void RetireUnclaimedPrewarm(std::vector<std::shared_ptr<const void>>& retired);
    /// FIX-GTS-468: the shader modules the precompile made (program hash, permutation). Once its
    /// unused pipelines are retired, the modules no live pipeline uses go back to being stored
    /// (loaded again on first use), as before the precompile.
    std::vector<std::pair<u64, size_t>> prewarm_loaded;
    /// FIX-GTS-468: programs the precompile listed (decoded shader metadata for every stored
    /// program; a normal start lists only the ones its draws use). Dropped with the modules when
    /// nothing uses them; a draw lists them from the store again (GetProgram).
    std::vector<u64> prewarm_programs;
    void ReleasePrewarmModules();
    /// FIX-SGT-396: pipelines or builds went since the last release of idle store-read modules.
    bool stored_modules_dirty{};
    void ReleaseIdleStoredModules();
    /// PERF-076: new graphics pipelines build in the background while their draws are skipped.
    static bool AsyncPipelines();
    static bool WritesMemory(const std::array<const Shader::Info*, MaxShaderStages>& infos);
    bool PreservesDepthOutput() const;
    bool NeverSkipped(const std::array<const Shader::Info*, MaxShaderStages>& infos);
    /// DIAG-GTS-515: which of NeverSkipped's rules holds (0: none; 1 one-off, 2 rebuild, 3 GT7
    /// one-shot, 4 depth only, 5 learned one-off, 6 tessellation).
    u32 NeverSkippedReason(const std::array<const Shader::Info*, MaxShaderStages>& infos);
    /// DIAG-GTS-515: why a draw waits for its pipeline instead of being skipped (MenuWaits).
    u32 WaitReason();
    /// FIX-GTS-517: a one-off draw's bounded wait hands its build back (skipped_build).
    static bool OneOffBounded();
    struct MenuWaitTally; ///< DIAG-GTS-515
    struct AsyncStats {
        u64 deferred{};
        u64 installed{};
        u64 skipped_draws{};
        u64 skipped_translating{}; ///< SHD-005
    } async_stats;
    /// SHD-005: a draw of a race skipped while its new shader translates on a worker, instead of
    /// the command thread waiting for the translation.
    bool SkipTranslationWait(Shader::SwStage sw_stage, const Shader::ShaderParams& params);
    /// PERF-GT7-115: the draw's wait for its hull shader translation is bounded by the window's
    /// budget (SHADGT_HS_WAIT_BUDGET_MS), under SHD-005's conditions (async pipelines, not a forced
    /// or one-off wait).
    bool HullWaitBudgeted(Shader::SwStage sw_stage, const Shader::ShaderParams& params);
    tsl::robin_map<u64, bool> code_writes_memory; ///< by program hash
    bool translation_skipped{};
    struct PrewarmStats {
        u64 installed{};
        u64 skipped{};
        u64 hits{};
        u64 cancelled{};
        u64 promoted{};
        u64 built_before{};
        double ms{};
        std::chrono::steady_clock::time_point since{};
    } prewarm_stats;
    std::jthread prewarm_reader;
    LookupLock lookup_mutex; // PERF-047, PERF-060; NAT-031: shared for job threads
    u32 unlocked_required_waits{}; // Protected by lookup_mutex.
    bool force_wait{};       ///< shadgt7 FIX-198 (lookup lock held)
    bool wait_for_shaders{}; ///< shadgt7 PERF-GT7-020 (lookup lock held)
    bool shaders_unlocked{}; ///< shadgt7 PERF-GT7-036 (lookup lock held)
    std::shared_ptr<PipelineBuild> skipped_build; ///< shadgt7 PERF-GT7-020 (FIX-GTS-517)

    /// FIX-078: a shader the read-ahead found with no matching translation is translated on a
    /// worker thread; the draw that needs it takes the result (or waits for it) instead of
    /// translating it on the command thread, one shader after another, under the lookup lock.
    struct TranslateJob {
        explicit TranslateJob(const Shader::RuntimeInfo& runtime_info_)
            : runtime_info{runtime_info_} {}
        Shader::HwStage hw_stage;
        Shader::SwStage sw_stage;
        u64 hash;
        std::array<u32, Shader::ShaderParams::NumShaderUserData> user_data;
        std::span<const u32> code; // FIX-160: over code_copy, not guest memory
        std::vector<u32> code_copy;
        std::vector<Common::FetchCodeSnapshot> fetch_code;
        VAddr code_base{};
        Shader::RuntimeInfo runtime_info;
        Shader::Backend::Bindings start;
        std::unique_ptr<Shader::Info> info;
        // Owns the IR pools and resolved inputs until worker emission completes.
        std::shared_ptr<void> prepared_translation;
        std::vector<u32> spv;
        vk::ShaderModule module{};
        double translate_ms{};
        /// Set when harvested: its specialization, and when it became ready.
        Shader::StageSpecialization spec;
        std::chrono::steady_clock::time_point ready_since{};
        std::chrono::steady_clock::time_point retry_after{};
        std::chrono::steady_clock::time_point queued_at{};
        u32 diag_id{};     ///< DIAG-GT7-073 (port)
        bool diag_ahead{}; ///< DIAG-GT7-073 (port): queued by a read-ahead state
        bool required{}; // protected by the translation queue mutex until claimed
        bool retry_direct_only{}; // fixed before the job is published to workers
        bool cancelled{}; // published before done
        bool failure_reported{};
        std::atomic<bool> done{};
        std::mutex mutex;
        std::condition_variable cv;
        /// FIX-SGT-411: a shader the store lacked, queued or being translated.
        NewShaderWork new_shader_work;
    };
    class TranslateWorkers;
    bool AsyncTranslation() const;
    void NoteRequiredTranslations(u64 hash, Shader::HwStage hw_stage, Shader::SwStage sw_stage,
                                  const Shader::RuntimeInfo& runtime_info,
                                  const Shader::Backend::Bindings& binding);
    static thread_local std::vector<std::shared_ptr<TranslateJob>> unlocked_translations;
    static thread_local std::vector<std::shared_future<StoredListing>> unlocked_listings;
    /// FIX-078 (lookup lock held): moves the finished translations of a program to its ready
    /// list, first waiting for its unfinished ones when `wait`.
    /// PERF-GT7-115: false when a `budgeted` wait ran out before the translation was done.
    bool HarvestTranslations(u64 hash, bool wait, Shader::HwStage hw_stage,
                             Shader::SwStage sw_stage, const Shader::RuntimeInfo& runtime_info,
                             const Shader::Backend::Bindings& binding, bool budgeted = false);
    /// FIX-078 (lookup lock held): a ready translation made for the inputs of this lookup. A draw
    /// (`insert`) adds it as a permutation; the read-ahead only learns it exists. Translations
    /// no draw matches (made from read-ahead states that were never drawn) are dropped later.
    bool TakeReadyTranslation(Shader::HwStage hw_stage, Shader::SwStage sw_stage, u64 hash,
                              Program& program, const Shader::ShaderParams& params,
                              const Shader::RuntimeInfo& runtime_info,
                              const Shader::Backend::Bindings& binding, bool insert);
#ifndef NDEBUG
    /// DIAG-GT7-013 (port, Debug builds): why a worker's translation becomes a new permutation.
    void LogNewPermutation(const Program& program, Shader::HwStage hw_stage,
                           const Shader::ShaderParams& params,
                           const Shader::RuntimeInfo& runtime_info,
                           const Shader::Backend::Bindings& binding);
#endif
    /// FIX-078 (lookup lock held): queues a translation; false when one with the same inputs is
    /// already queued.
    /// FEAT-GTS-470: records a stored translation on a draw's first use (record mode).
    void RecordStoredUse(Shader::HwStage hw_stage, Shader::SwStage sw_stage,
                         const Shader::ShaderParams& params,
                         const Shader::RuntimeInfo& runtime_info,
                         const Shader::Backend::Bindings& start, size_t perm_idx);
    bool QueueTranslation(Shader::HwStage hw_stage, Shader::SwStage sw_stage,
                          const Shader::ShaderParams& params,
                          const Shader::RuntimeInfo& runtime_info,
                          const Shader::Backend::Bindings& start, bool speculative = false);
    tsl::robin_map<u64, std::vector<std::shared_ptr<TranslateJob>>> translate_jobs;
    tsl::robin_map<u64, std::vector<std::shared_ptr<TranslateJob>>> ready_translations;
    /// FIX-SGT-094 (lookup lock held): whether a translation of this shader may start now, given
    /// the SRT walker storage (translation_retry.h); NoteWalkerRefused keeps a refused walker's
    /// size, NoteWalkerTranslated forgets it.
    bool WalkerTranslationAllowed(u64 pgm_hash, Shader::HwStage hw_stage);
    void NoteWalkerRefused(u64 pgm_hash, Shader::HwStage hw_stage, size_t bytes);
    void NoteWalkerTranslated(u64 pgm_hash, Shader::HwStage hw_stage);
    tsl::robin_map<u64, size_t> walker_refused; ///< by HashCombine(program, stage): bytes
    WalkerWallBudget walker_wall{};
    std::chrono::steady_clock::time_point walker_attempt{};
    u64 walker_skips{}, walker_wall_skips{};
    u64 walker_refused_entries{}; ///< refused stored permutations (listings)
    std::chrono::steady_clock::time_point walker_report{std::chrono::steady_clock::now()};
    /// FIX-078: while set, a draw's own missing translations are queued (all its stages at
    /// once) instead of made here one by one; `deferred_miss` tells that one was.
    bool defer_misses{};
    bool deferred_miss{};
    struct {
        u64 queued{};
        u64 used{};
        u64 expired{};
        u64 duplicate{};
        u64 failed{};
        u64 waited{};
        double wait_ms{};
        double translate_ms{};
        // DIAG-GT7-123 (port): the waits by stage (Shader::SwStage), and by why they waited.
        u64 waited_stage[8]{};
        double wait_ms_stage[8]{};
        u64 waited_writer{}, waited_forced{}, waited_shaders{}, waited_dropped{};
        std::chrono::steady_clock::time_point since{};
    } translate_stats;
    std::unique_ptr<TranslateWorkers> translate_workers;

    class StoreReaders;
    std::unordered_map<u64, std::shared_future<StoredListing>> pending_listings;
    std::unique_ptr<StoreReaders> store_readers;
    /// PERF-GT7-118: a stored permutation's module, made by a store reader from the SPIR-V it
    /// read ahead (SHADGT_PREFETCH_MODULES=0: not made); LoadStoredModule takes it.
    void PrefetchStoredModule(u64 pgm_hash, size_t perm_idx, const std::vector<u32>& words);
    std::mutex prefetched_mutex;
    std::unordered_map<u64, vk::ShaderModule> prefetched_modules; ///< by HashCombine(program, permutation)
    /// The keys in the order they were made: past MaxPrefetchedModules waiting, the oldest is
    /// destroyed (a stored permutation no draw matches would otherwise stay for the session).
    std::deque<u64> prefetched_order;
    static constexpr size_t MaxPrefetchedModules = 1024;
    u64 prefetched_evicted = 0; ///< under prefetched_mutex

    // Last member, so the workers stop before anything they use is destroyed.
    std::unique_ptr<PipelineBuildWorkers> build_workers;
};

} // namespace Vulkan
